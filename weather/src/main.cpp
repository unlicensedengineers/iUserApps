// Weather (Figma Apps 14): the forecast for a place, from Open-Meteo
// (api.open-meteo.com, no key), fetched with /bin/curl in the background
// and kept in ~/.local/share/weather so the last one shows without a
// connection. The place is searched with Open-Meteo's geocoding.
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
constexpr int kHeader = 53;
constexpr int kHours = 12;
constexpr int kDays = 10;
constexpr int kMaxHourly = 24 * kDays;
constexpr int kMaxPlaces = 8;

using ui::Color;
using ui::Rect;

void copy(char* out, std::size_t size, const char* text) {
    std::size_t i = 0;
    for (; text && text[i] && i + 1 < size; ++i) out[i] = text[i];
    if (size) out[i] = '\0';
}
void copy_n(char* out, std::size_t size, const char* text, std::size_t n) {
    std::size_t i = 0;
    for (; i < n && text[i] && i + 1 < size; ++i) out[i] = text[i];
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
    static Cached cache[64];
    static int next = 0;
    const std::uint32_t key = static_cast<std::uint32_t>(color.r) << 16 | static_cast<std::uint32_t>(color.g) << 8 | color.b;
    for (Cached& c : cache) {
        if (c.size == size && c.color == key && c.generation == ui::theme_generation() && std::strcmp(c.name, name) == 0) {
            return c.image.valid() ? &c.image : nullptr;
        }
    }
    Cached& c = cache[next];
    next = (next + 1) % 64;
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
const ui::Font& huge() { static ui::Font f; static bool t = false; return em("Inter-Medium.ttf", 112, f, t, ui::theme().fontHeading()); }
const ui::Font& semi18() { static ui::Font f; static bool t = false; return em("Inter-SemiBold.ttf", 18, f, t, ui::theme().fontHeading()); }
const ui::Font& mono17() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Medium.ttf", 17, f, t, ui::theme().fontMono()); }
const ui::Font& mono13() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 13, f, t, ui::theme().fontMono()); }
const ui::Font& mono12() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 12, f, t, ui::theme().fontMono()); }
const ui::Font& mono11() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 11, f, t, ui::theme().fontMono()); }
const ui::Font& mono10() { static ui::Font f; static bool t = false; return em("JetBrainsMono-Regular.ttf", 10, f, t, ui::theme().fontMono()); }

// ---- files ---------------------------------------------------------------------

void data_path(char* out, std::size_t size, const char* file) {
    const char* home = getenv("HOME");
    std::snprintf(out, size, "%s/.local/share/weather%s%s", home ? home : "", file ? "/" : "", file ? file : "");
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
std::size_t read_file(const char* path, char* out, std::size_t size) {
    const std::FileHandle f = std::open(path, O_RDONLY);
    if (f == fail) return 0;
    std::uint64_t total = 0;
    while (total + 1 < size) {
        const std::uint64_t n = std::read(f, out + total, size - 1 - total);
        if (n == fail || n == 0) break;
        total += n;
    }
    std::close(f);
    out[total] = '\0';
    return static_cast<std::size_t>(total);
}
void write_file(const char* path, const char* data, std::size_t n) {
    const std::FileHandle f = std::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (f == fail) return;
    std::write(f, data, n);
    std::close(f);
}

// ---- JSON, as much as the forecast needs --------------------------------------------

const char* skip_ws(const char* p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p;
    return p;
}
// Past a value (string, number, object, array, literal) starting at p.
const char* skip_value(const char* p, const char* end) {
    p = skip_ws(p, end);
    if (p >= end) return end;
    if (*p == '"') {
        for (++p; p < end && *p != '"'; ++p) {
            if (*p == '\\') ++p;
        }
        return p < end ? p + 1 : end;
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        for (; p < end; ++p) {
            if (*p == '"') {
                p = skip_value(p, end) - 1;
                continue;
            }
            if (*p == '{' || *p == '[') ++depth;
            else if (*p == '}' || *p == ']') {
                if (--depth == 0) return p + 1;
            }
        }
        return end;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']') ++p;
    return p;
}
// The value of a key directly inside the object at obj ('{'), or nullptr.
const char* member(const char* obj, const char* end, const char* key) {
    if (!obj) return nullptr;
    const char* p = skip_ws(obj, end);
    if (p >= end || *p != '{') return nullptr;
    const char* close = skip_value(p, end);
    ++p;
    const std::size_t kl = std::strlen(key);
    while (p < close) {
        p = skip_ws(p, close);
        if (*p != '"') break;
        const char* name = p + 1;
        const char* after = skip_value(p, close);
        const bool match = static_cast<std::size_t>(after - 1 - name) == kl && std::strncmp(name, key, kl) == 0;
        p = skip_ws(after, close);
        if (*p != ':') break;
        p = skip_ws(p + 1, close);
        if (match) return p;
        p = skip_ws(skip_value(p, close), close);
        if (*p == ',') ++p;
    }
    return nullptr;
}
double number(const char* p, double fallback = 0) {
    if (!p) return fallback;
    bool neg = false;
    if (*p == '-') neg = true, ++p;
    if (!(*p >= '0' && *p <= '9')) return fallback;
    double v = 0;
    while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
    if (*p == '.') {
        double scale = 0.1;
        for (++p; *p >= '0' && *p <= '9'; ++p, scale /= 10) v += (*p - '0') * scale;
    }
    if (*p == 'e' || *p == 'E') {
        ++p;
        bool eneg = false;
        if (*p == '-' || *p == '+') eneg = *p++ == '-';
        int e = 0;
        while (*p >= '0' && *p <= '9') e = e * 10 + (*p++ - '0');
        for (int i = 0; i < e; ++i) v = eneg ? v / 10 : v * 10;
    }
    return neg ? -v : v;
}
void string_at(const char* p, char* out, std::size_t size) {
    out[0] = '\0';
    if (!p || *p != '"') return;
    std::size_t o = 0;
    for (++p; *p && *p != '"' && o + 1 < size; ++p) {
        if (*p == '\\' && p[1]) ++p;
        out[o++] = *p;
    }
    out[o] = '\0';
}
// The numbers of an array (null as `missing`); returns how many.
int numbers(const char* p, const char* end, double* out, int max, double missing = -999) {
    if (!p || *p != '[') return 0;
    const char* close = skip_value(p, end);
    int n = 0;
    ++p;
    while (p < close && n < max) {
        p = skip_ws(p, close);
        if (*p == ']') break;
        out[n++] = *p == 'n' ? missing : number(p, missing);
        p = skip_ws(skip_value(p, close), close);
        if (*p == ',') ++p;
    }
    return n;
}
int strings(const char* p, const char* end, char (*out)[20], int max) {
    if (!p || *p != '[') return 0;
    const char* close = skip_value(p, end);
    int n = 0;
    ++p;
    while (p < close && n < max) {
        p = skip_ws(p, close);
        if (*p == ']') break;
        string_at(p, out[n++], 20);
        p = skip_ws(skip_value(p, close), close);
        if (*p == ',') ++p;
    }
    return n;
}

// ---- the forecast -----------------------------------------------------------------

struct Forecast {
    bool valid;
    char now[20];               // the place's time now, "2026-12-07T12:45"
    double temp, feels, humidity, dew, wind, windDir, gusts, pressure;
    int code;
    bool day;
    int hourCount;
    char hourTime[kMaxHourly][20];
    double hourTemp[kMaxHourly], hourProb[kMaxHourly], hourCode[kMaxHourly], hourDay[kMaxHourly], hourPressure[kMaxHourly];
    int dayCount;
    char dayDate[kDays][20], sunrise[kDays][20], sunset[kDays][20];
    double dayCode[kDays], dayMax[kDays], dayMin[kDays], dayProb[kDays], dayUv[kDays];
};
Forecast gF;

bool parse_forecast(const char* json, std::size_t length) {
    static Forecast f;
    f = Forecast {};
    const char* end = json + length;
    const char* root = skip_ws(json, end);
    const char* cur = member(root, end, "current");
    const char* hourly = member(root, end, "hourly");
    const char* daily = member(root, end, "daily");
    if (!cur || !hourly || !daily) return false;
    string_at(member(cur, end, "time"), f.now, sizeof(f.now));
    f.temp = number(member(cur, end, "temperature_2m"));
    f.feels = number(member(cur, end, "apparent_temperature"));
    f.humidity = number(member(cur, end, "relative_humidity_2m"));
    f.dew = number(member(cur, end, "dew_point_2m"));
    f.wind = number(member(cur, end, "wind_speed_10m"));
    f.windDir = number(member(cur, end, "wind_direction_10m"));
    f.gusts = number(member(cur, end, "wind_gusts_10m"));
    f.pressure = number(member(cur, end, "pressure_msl"));
    f.code = static_cast<int>(number(member(cur, end, "weather_code")));
    f.day = number(member(cur, end, "is_day"), 1) != 0;
    f.hourCount = strings(member(hourly, end, "time"), end, f.hourTime, kMaxHourly);
    numbers(member(hourly, end, "temperature_2m"), end, f.hourTemp, kMaxHourly);
    numbers(member(hourly, end, "precipitation_probability"), end, f.hourProb, kMaxHourly, 0);
    numbers(member(hourly, end, "weather_code"), end, f.hourCode, kMaxHourly, 0);
    numbers(member(hourly, end, "is_day"), end, f.hourDay, kMaxHourly, 1);
    numbers(member(hourly, end, "pressure_msl"), end, f.hourPressure, kMaxHourly);
    f.dayCount = strings(member(daily, end, "time"), end, f.dayDate, kDays);
    strings(member(daily, end, "sunrise"), end, f.sunrise, kDays);
    strings(member(daily, end, "sunset"), end, f.sunset, kDays);
    numbers(member(daily, end, "weather_code"), end, f.dayCode, kDays, 0);
    numbers(member(daily, end, "temperature_2m_max"), end, f.dayMax, kDays);
    numbers(member(daily, end, "temperature_2m_min"), end, f.dayMin, kDays);
    numbers(member(daily, end, "precipitation_probability_max"), end, f.dayProb, kDays, 0);
    numbers(member(daily, end, "uv_index_max"), end, f.dayUv, kDays, 0);
    if (!f.now[0] || f.hourCount == 0 || f.dayCount == 0) return false;
    f.valid = true;
    gF = f;
    return true;
}

// The hour of now in the hourly list.
int now_index() {
    for (int i = 0; i < gF.hourCount; ++i) {
        if (std::strncmp(gF.hourTime[i], gF.now, 13) == 0) return i;
    }
    return 0;
}

// WMO weather codes: words and an icon.
const char* condition(int code) {
    switch (code) {
        case 0: return "Clear";
        case 1: return "Mostly clear";
        case 2: return "Partly cloudy";
        case 3: return "Overcast";
        case 45: case 48: return "Fog";
        case 51: case 53: case 55: return "Drizzle";
        case 56: case 57: return "Freezing drizzle";
        case 61: return "Light rain";
        case 63: return "Rain";
        case 65: return "Heavy rain";
        case 66: case 67: return "Freezing rain";
        case 71: return "Light snow";
        case 73: return "Snow";
        case 75: return "Heavy snow";
        case 77: return "Snow grains";
        case 80: return "Light showers";
        case 81: return "Showers";
        case 82: return "Heavy showers";
        case 85: case 86: return "Snow showers";
        case 95: return "Thunderstorm";
        case 96: case 99: return "Thunderstorm with hail";
        default: return "Unknown";
    }
}
const char* icon_for(int code, bool day) {
    if (code <= 1) return day ? "sun" : "moon";
    if (code == 2) return day ? "cloud-sun" : "moon";
    if (code == 3) return "cloud";
    if (code == 45 || code == 48) return "cloud-fog";
    if (code >= 51 && code <= 57) return "cloud-drizzle";
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return "cloud-rain";
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return "cloud-snow";
    if (code >= 95) return "cloud-lightning";
    return "cloud";
}
// The icon's colour: sun yellow, rain blue, the rest the text's.
Color icon_colour(int code, bool day) {
    const ui::Theme& t = ui::theme();
    if (code <= 2 && day) return t.color("app/yellow", t.text);
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82) || code >= 95) return t.color("app/blue", t.accent);
    return t.color("text/strong", t.text);
}

const char* compass(double degrees) {
    static const char* const kDirs[8] = { "north", "north-east", "east", "south-east", "south", "south-west", "west", "north-west" };
    const int i = static_cast<int>((degrees + 22.5) / 45.0) % 8;
    return kDirs[i < 0 ? 0 : i];
}
// "2026-12-07T08:21": the minutes into the day; -1 if not a time.
int minutes_of(const char* isoTime) {
    const char* t = isoTime;
    while (*t && *t != 'T') ++t;
    if (!*t || !t[1] || !t[5]) return -1;
    return ((t[1] - '0') * 10 + (t[2] - '0')) * 60 + (t[4] - '0') * 10 + (t[5] - '0');
}
int weekday_of(const char* date) {
    const int y = (date[0] - '0') * 1000 + (date[1] - '0') * 100 + (date[2] - '0') * 10 + (date[3] - '0');
    const int m = (date[5] - '0') * 10 + (date[6] - '0');
    const int d = (date[8] - '0') * 10 + (date[9] - '0');
    return std::tz::weekday(std::tz::days_from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d)));
}

// ---- the place ------------------------------------------------------------------------

struct Place {
    char name[64];
    char country[48];
    double lat, lon;
};
Place gPlace;
bool gHavePlace = false;
Place gFound[kMaxPlaces];
char gFoundRegion[kMaxPlaces][48];
int gFoundCount = 0;

void format_coord(char* out, std::size_t size, double v) {
    const bool neg = v < 0;
    if (neg) v = -v;
    long long whole = static_cast<long long>(v);
    long long frac = static_cast<long long>((v - static_cast<double>(whole)) * 10000 + 0.5);
    if (frac >= 10000) {
        frac -= 10000;
        ++whole;
    }
    std::snprintf(out, size, "%s%lld.%04lld", neg ? "-" : "", whole, frac);
}

void load_place() {
    char path[256], text[256];
    data_path(path, sizeof(path), "place.txt");
    if (!read_file(path, text, sizeof(text))) return;
    char* f[4] = {};
    int n = 0;
    for (char* p = text; n < 4;) {
        f[n++] = p;
        while (*p && *p != '\t' && *p != '\n') ++p;
        if (!*p || *p == '\n') {
            *p = '\0';
            break;
        }
        *p++ = '\0';
    }
    if (n < 4) return;
    copy(gPlace.name, sizeof(gPlace.name), f[0]);
    copy(gPlace.country, sizeof(gPlace.country), f[1]);
    gPlace.lat = number(f[2]);
    gPlace.lon = number(f[3]);
    gHavePlace = gPlace.name[0] != '\0';
}
void save_place() {
    make_data_dir();
    char path[256], text[256], lat[24], lon[24];
    format_coord(lat, sizeof(lat), gPlace.lat);
    format_coord(lon, sizeof(lon), gPlace.lon);
    const int n = std::snprintf(text, sizeof(text), "%s\t%s\t%s\t%s\n", gPlace.name, gPlace.country, lat, lon);
    data_path(path, sizeof(path), "place.txt");
    if (n > 0) write_file(path, text, static_cast<std::size_t>(n));
}

void url_encode(const char* in, char* out, std::size_t size) {
    static const char* const kHex = "0123456789ABCDEF";
    std::size_t o = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(in); *p && o + 4 < size; ++p) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '.' || *p == '_') {
            out[o++] = static_cast<char>(*p);
        } else {
            out[o++] = '%';
            out[o++] = kHex[*p >> 4];
            out[o++] = kHex[*p & 15];
        }
    }
    out[o] = '\0';
}

// ---- the place sheet ---------------------------------------------------------------------

class PlaceSheet : public ui::Sheet {
public:
    explicit PlaceSheet(ui::Window* w)
        : ui::Sheet(w), heading_(this), query_(this), search_(this), status_(this), list_(this), cancel_(this), choose_(this) {
        heading_.set_font(&ui::theme().fontTitle());
        heading_.set_text("Choose a place");
        query_.set_placeholder("A town or city");
        search_.set_text("Search");
        status_.set_color(&ui::Theme::textDim);
        list_.draw_row = [](ui::Canvas& c, int row, const Rect& r, bool selected) {
            (void)selected;   // the selection is the soft accent: ink stays
            const ui::Theme& t = ui::theme();
            c.text({ r.x + 12, r.y, r.width / 2, r.height }, gFound[row].name, t.font(), t.text,
                   ui::AlignLeft | ui::AlignMiddle);
            char where[120];
            std::snprintf(where, sizeof(where), "%s%s%s", gFoundRegion[row], gFoundRegion[row][0] ? ", " : "", gFound[row].country);
            c.text({ r.x + r.width / 2, r.y, r.width / 2 - 12, r.height }, where, t.fontSmall(), t.textDim,
                   ui::AlignRight | ui::AlignMiddle);
        };
        cancel_.set_text("Cancel");
        choose_.set_text("Choose").set_style(ui::Button::Style::Primary);
        cancel_.on_click = [this] { close_sheet(); };
        choose_.on_click = [this] {
            const int row = list_.selected();
            if (row < 0 || row >= gFoundCount) return;
            close_sheet();
            if (on_choose) on_choose(row);
        };
        search_.on_click = [this] {
            if (on_search && query_.text()[0]) on_search(query_.text());
        };
        query_.on_enter = [this](const char* text) {
            if (on_search && text[0]) on_search(text);
        };
        set_footer(64);
    }
    void show() {
        gFoundCount = 0;
        list_.set_count(0);
        status_.set_text("Weather is from Open-Meteo; the place you search for is sent to it.");
        open_sheet({ 460, 420 });
        window()->set_default_button(&choose_);
        window()->set_cancel_button(&cancel_);
        window()->focus(&query_);
    }
    void results(const char* message) {
        list_.set_count(gFoundCount);
        if (gFoundCount) list_.set_selected(0);
        status_.set_text(message);
    }
    ui::Callback<void(const char*)> on_search;
    ui::Callback<void(int)> on_choose;

protected:
    void place() override {
        const Rect c = card();
        heading_.set_bounds({ c.x + 24, c.y + 20, c.width - 48, 22 });
        query_.set_bounds({ c.x + 24, c.y + 56, c.width - 48 - 88, 32 });
        search_.set_bounds({ c.right() - 24 - 80, c.y + 56, 80, 32 });
        status_.set_bounds({ c.x + 24, c.y + 94, c.width - 48, 20 });
        list_.set_bounds({ c.x + 16, c.y + 120, c.width - 32, c.height - 120 - 64 - 12 });
        const int by = c.bottom() - 16 - 32;
        choose_.set_bounds({ c.right() - 24 - 88, by, 88, 32 });
        cancel_.set_bounds({ c.right() - 24 - 88 - 8 - 88, by, 88, 32 });
    }

private:
    ui::Label heading_;
    ui::TextBox query_;
    ui::Button search_;
    ui::Label status_;
    ui::ListBox list_;
    ui::Button cancel_;
    ui::Button choose_;
};

enum class Job : std::uint8_t { None, Forecast, Search };

}  // namespace

// ---- the window ----------------------------------------------------------------------------

class WeatherApp : public ui::Window {
public:
    WeatherApp() : choosePlace_(this), retry_(this), sheet_(this) {}

protected:
    void on_create() override;
    void on_size(ui::Size) override { place(); }
    void on_paint(ui::Canvas& c, const Rect& dirty) override;
    void on_mouse_down(const ui::MouseEvent& m) override;
    void on_timer(int id) override;
    bool on_key_down(const ui::KeyEvent& key) override;

private:
    void place();
    void fetch();
    void search(const char* query);
    bool run_curl(const char* url, const char* out);
    void job_done();
    void load_cache();
    double temp(double c) const { return fahrenheit_ ? c * 9.0 / 5.0 + 32.0 : c; }
    void deg(char* out, std::size_t size, double c) const;
    void paint_header(ui::Canvas& c);
    void paint_now(ui::Canvas& c, const Rect& r);
    void paint_hours(ui::Canvas& c, const Rect& r);
    void paint_tiles(ui::Canvas& c, int x, int y, int w);
    void paint_days(ui::Canvas& c, const Rect& r);
    void tile(ui::Canvas& c, const Rect& r, const char* iconName, const char* label, const char* value, const char* unit, const char* line);
    Rect unit_rect(int i) const { return { client_size().width - 24 - 84 + 4 + i * 38, 14, 38, 26 }; }
    Rect refresh_rect() const { return { client_size().width - 24 - 84 - 12 - 28, 13, 28, 28 }; }

    ui::Button choosePlace_;
    ui::Button retry_;
    PlaceSheet sheet_;
    bool fahrenheit_ = false;
    Job job_ = Job::None;
    std::uint64_t pid_ = fail;
    int poll_ = 0;
    int every_ = 0;
    char out_[256] = {};
    char error_[96] = {};
    std::uint64_t updated_ = 0;    // unix seconds of the forecast shown
};

void WeatherApp::on_create() {
    char path[256], text[16];
    data_path(path, sizeof(path), "units.txt");
    if (read_file(path, text, sizeof(text))) fahrenheit_ = text[0] == 'F';
    load_place();
    choosePlace_.set_text("Choose a place").set_style(ui::Button::Style::Primary);
    choosePlace_.on_click = [this] { sheet_.show(); };
    retry_.set_text("Try again");
    retry_.on_click = [this] { fetch(); };
    sheet_.on_search = [this](const char* q) { search(q); };
    sheet_.on_choose = [this](int row) {
        gPlace = gFound[row];
        gHavePlace = true;
        save_place();
        gF.valid = false;
        updated_ = 0;
        fetch();
        place();
    };
    load_cache();
    place();
    if (gHavePlace) fetch();
    every_ = set_timer(30 * 60 * 1000, true);
}

void WeatherApp::place() {
    const ui::Size s = client_size();
    choosePlace_.set_visible(!gHavePlace);
    choosePlace_.set_bounds({ (s.width - 140) / 2, s.height / 2 + 20, 140, 32 });
    retry_.set_visible(gHavePlace && !gF.valid && job_ == Job::None && error_[0]);
    retry_.set_bounds({ (s.width - 100) / 2, s.height / 2 + 10, 100, 32 });
    invalidate();
}

void WeatherApp::load_cache() {
    if (!gHavePlace) return;
    char path[256];
    data_path(path, sizeof(path), "forecast.json");
    static char json[256 * 1024];
    const std::size_t n = read_file(path, json, sizeof(json));
    if (n && parse_forecast(json, n)) {
        std::Stat st = {};
        if (std::stat(path, &st) != fail) updated_ = st.st_mtime;
    }
}

// curl to a file, in the background; the timer looks for its end.
bool WeatherApp::run_curl(const char* url, const char* out) {
    make_data_dir();
    copy(out_, sizeof(out_), out);
    std::unlink(out_);
    const char* const argv[] = { "/bin/curl", "-s", "-f", "-m", "25", "-o", out_, url, nullptr };
    static const char* const env[] = { "PATH=/bin:/usr/bin", nullptr };
    pid_ = std::spawn("/bin/curl", argv, env);
    if (pid_ == fail) return false;
    if (!poll_) poll_ = set_timer(250, true);
    return true;
}

void WeatherApp::fetch() {
    if (!gHavePlace || job_ != Job::None) return;
    char lat[24], lon[24], url[1024], out[256];
    format_coord(lat, sizeof(lat), gPlace.lat);
    format_coord(lon, sizeof(lon), gPlace.lon);
    std::snprintf(url, sizeof(url),
                  "https://api.open-meteo.com/v1/forecast?latitude=%s&longitude=%s"
                  "&current=temperature_2m,apparent_temperature,relative_humidity_2m,dew_point_2m,weather_code,is_day,"
                  "wind_speed_10m,wind_direction_10m,wind_gusts_10m,pressure_msl"
                  "&hourly=temperature_2m,precipitation_probability,weather_code,is_day,pressure_msl"
                  "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,sunrise,sunset,uv_index_max"
                  "&timezone=auto&forecast_days=10",
                  lat, lon);
    data_path(out, sizeof(out), "forecast.part");
    error_[0] = '\0';
    if (run_curl(url, out)) job_ = Job::Forecast;
    else copy(error_, sizeof(error_), "Couldn't start curl to fetch the forecast.");
    place();
}

void WeatherApp::search(const char* query) {
    if (job_ != Job::None) return;
    char q[200], url[512], out[256];
    url_encode(query, q, sizeof(q));
    std::snprintf(url, sizeof(url), "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=8&language=en&format=json", q);
    data_path(out, sizeof(out), "places.part");
    if (run_curl(url, out)) {
        job_ = Job::Search;
        sheet_.results("Searching\xE2\x80\xA6");
    } else {
        sheet_.results("Couldn't start curl to search.");
    }
}

void WeatherApp::job_done() {
    static char json[256 * 1024];
    const std::size_t n = read_file(out_, json, sizeof(json));
    const Job job = job_;
    job_ = Job::None;
    std::unlink(out_);
    if (job == Job::Forecast) {
        if (n && parse_forecast(json, n)) {
            char path[256];
            data_path(path, sizeof(path), "forecast.json");
            write_file(path, json, n);
            updated_ = std::getunixtime();
            error_[0] = '\0';
        } else {
            copy(error_, sizeof(error_), "Couldn't update: no connection to Open-Meteo.");
        }
        place();
        return;
    }
    // Places.
    gFoundCount = 0;
    const char* end = json + n;
    const char* res = n ? member(skip_ws(json, end), end, "results") : nullptr;
    if (res && *res == '[') {
        const char* close = skip_value(res, end);
        const char* p = res + 1;
        while (p < close && gFoundCount < kMaxPlaces) {
            p = skip_ws(p, close);
            if (*p != '{') break;
            Place& pl = gFound[gFoundCount];
            string_at(member(p, close, "name"), pl.name, sizeof(pl.name));
            string_at(member(p, close, "country"), pl.country, sizeof(pl.country));
            string_at(member(p, close, "admin1"), gFoundRegion[gFoundCount], sizeof(gFoundRegion[0]));
            pl.lat = number(member(p, close, "latitude"));
            pl.lon = number(member(p, close, "longitude"));
            if (pl.name[0]) ++gFoundCount;
            p = skip_ws(skip_value(p, close), close);
            if (*p == ',') ++p;
        }
    }
    if (!n) sheet_.results("Couldn't search: no connection to Open-Meteo.");
    else sheet_.results(gFoundCount ? "" : "No place by that name.");
}

void WeatherApp::on_timer(int id) {
    if (id == every_) {
        fetch();
        return;
    }
    if (id != poll_ || pid_ == fail) return;
    int status = 0;
    const std::uint64_t r = std::wait(pid_, &status, 1);
    if (r == 0) return;           // still running
    pid_ = fail;
    kill_timer(poll_);
    poll_ = 0;
    job_done();
}

void WeatherApp::deg(char* out, std::size_t size, double c) const {
    const double v = temp(c);
    const int r = static_cast<int>(v < 0 ? v - 0.5 : v + 0.5);
    std::snprintf(out, size, "%d\xC2\xB0", r);
}

// ---- painting ---------------------------------------------------------------------------------

void WeatherApp::paint_header(ui::Canvas& c) {
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    c.fill({ 0, 0, s.width, kHeader }, t.window);
    c.fill({ 0, kHeader - 1, s.width, 1 }, t.divider);
    const Color strong = t.color("text/strong", t.text);
    if (const ui::Image* im = icon("map-pin", t.accent, 18)) c.image(*im, ui::Point { 22, 17 });
    char title[128];
    if (gHavePlace) std::snprintf(title, sizeof(title), "%s, %s", gPlace.name, gPlace.country);
    else copy(title, sizeof(title), "No place chosen");
    const int tw = semi18().width(title);
    c.text({ 48, 0, tw + 4, kHeader - 1 }, title, semi18(), t.text, ui::AlignLeft | ui::AlignMiddle);
    if (const ui::Image* im = icon("chevron-down", strong)) c.image(*im, ui::Point { 48 + tw + 10, 18 });
    // Updated, refresh, °C / °F.
    char upd[96];
    if (job_ == Job::Forecast) copy(upd, sizeof(upd), "Updating\xE2\x80\xA6");
    else if (error_[0] && gF.valid) copy(upd, sizeof(upd), "Offline: showing the last forecast");
    else if (updated_) {
        char clock[16];
        std::tz::clock_text(clock, sizeof(clock), std::tz::local(static_cast<std::int64_t>(updated_)), false);
        std::snprintf(upd, sizeof(upd), "Updated %s", clock);
    } else {
        upd[0] = '\0';
    }
    const Rect rr = refresh_rect();
    c.text({ rr.x - 8 - 260, 0, 260, kHeader - 1 }, upd, t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
    if (const ui::Image* im = icon("refresh", gHavePlace ? strong : t.textDisabled)) c.image(*im, ui::Point { rr.x + 6, rr.y + 6 });
    const Rect well = { unit_rect(0).x - 4, 10, 84, 34 };
    c.fill_rounded(well, 8, t.subtle);
    static const char* const kUnits[2] = { "\xC2\xB0" "C", "\xC2\xB0" "F" };
    for (int i = 0; i < 2; ++i) {
        const Rect r = unit_rect(i);
        const bool on = fahrenheit_ == (i == 1);
        if (on) {
            c.fill_rounded(r, 6, t.window);
            c.frame(r, t.border, 1, 6);
        }
        c.text(r, kUnits[i], on ? t.fontMedium() : t.font(), on ? t.text : strong, ui::AlignCenter | ui::AlignMiddle);
    }
}

void WeatherApp::paint_now(ui::Canvas& c, const Rect& r) {
    const ui::Theme& t = ui::theme();
    c.fill_rounded(r, 12, t.window);
    c.frame(r, t.border, 1, 12);
    if (const ui::Image* im = icon(icon_for(gF.code, gF.day), icon_colour(gF.code, gF.day), 68)) {
        c.image(*im, ui::Point { r.x + 26, r.y + 74 });
    }
    char big[16];
    deg(big, sizeof(big), gF.temp);
    c.text({ r.x + 120, r.y + 18, 300, 130 }, big, huge(), t.text, ui::AlignLeft | ui::AlignMiddle);
    c.text({ r.x + 120, r.y + 148, 300, 24 }, condition(gF.code), semi18(), t.text, ui::AlignLeft | ui::AlignMiddle);
    char feels[16], hi[16], lo[16], line[96];
    deg(feels, sizeof(feels), gF.feels);
    deg(hi, sizeof(hi), gF.dayMax[0]);
    deg(lo, sizeof(lo), gF.dayMin[0]);
    std::snprintf(line, sizeof(line), "Feels like %s  \xC2\xB7  H %s  L %s", feels, hi, lo);
    c.text({ r.x + 120, r.y + 174, 400, 18 }, line, mono12(), t.color("text/strong", t.text), ui::AlignLeft | ui::AlignMiddle);
    // Rain (or snow) on its way in the next 12 hours.
    const int now = now_index();
    int from = -1, hours = 0;
    bool snow = false;
    for (int i = now + 1; i < now + kHours && i < gF.hourCount; ++i) {
        if (gF.hourProb[i] >= 50 && from < 0) from = i;
        if (from >= 0) {
            if (gF.hourProb[i] < 40) break;
            ++hours;
            const int code = static_cast<int>(gF.hourCode[i]);
            snow = snow || (code >= 71 && code <= 77) || code == 85 || code == 86;
        }
    }
    if (from >= 0) {
        const Color violet = t.color("app/violet", t.accent);
        const Rect box = { r.right() - 24 - 250, r.y + 65, 250, 86 };
        c.fill_rounded(box, 8, ui::blend(t.window, violet, 30));
        if (const ui::Image* im = icon("umbrella", violet)) c.image(*im, ui::Point { box.x + 14, box.y + 16 });
        char hour[4], head[48], body[96];
        copy_n(hour, sizeof(hour), gF.hourTime[from] + 11, 2);
        std::snprintf(head, sizeof(head), "%s from %s:00", snow ? "Snow" : "Rain", hour);
        std::snprintf(body, sizeof(body), "%s likely for about %d hour%s.", snow ? "Snow" : "Rain", hours, hours == 1 ? "" : "s");
        c.text({ box.x + 36, box.y + 12, box.width - 50, 24 }, head, t.fontMedium(), violet, ui::AlignLeft | ui::AlignMiddle);
        c.text({ box.x + 14, box.y + 40, box.width - 28, 18 }, body, t.fontSmall(), violet, ui::AlignLeft | ui::AlignMiddle);
        c.text({ box.x + 14, box.y + 58, box.width - 28, 18 }, "Take a coat if you go out.", t.fontSmall(), violet, ui::AlignLeft | ui::AlignMiddle);
    }
}

void WeatherApp::paint_hours(ui::Canvas& c, const Rect& r) {
    const ui::Theme& t = ui::theme();
    c.fill_rounded(r, 12, t.window);
    c.frame(r, t.border, 1, 12);
    c.text({ r.x + 20, r.y + 14, 200, 20 }, "Next 12 hours", t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    const int now = now_index();
    const int colW = (r.width - 40) / kHours;
    const Color blue = t.color("app/blue", t.accent);
    for (int k = 0; k < kHours && now + k < gF.hourCount; ++k) {
        const int i = now + k;
        const int cx = r.x + 20 + k * colW + colW / 2;
        char label[8];
        if (k == 0) copy(label, sizeof(label), "Now");
        else copy_n(label, sizeof(label), gF.hourTime[i] + 11, 2);
        c.text({ cx - 30, r.y + 44, 60, 16 }, label, mono11(), k == 0 ? t.text : t.textDim, ui::AlignCenter | ui::AlignMiddle);
        const int code = static_cast<int>(gF.hourCode[i]);
        const bool day = gF.hourDay[i] != 0;
        if (const ui::Image* im = icon(icon_for(code, day), icon_colour(code, day), 18)) c.image(*im, ui::Point { cx - 9, r.y + 70 });
        char tt[16];
        deg(tt, sizeof(tt), gF.hourTemp[i]);
        c.text({ cx - 30, r.y + 96, 60, 18 }, tt, mono13(), t.text, ui::AlignCenter | ui::AlignMiddle);
        // The chance of rain: a bar, then the number.
        const int prob = static_cast<int>(gF.hourProb[i] + 0.5);
        const Rect track = { cx - 3, r.y + 122, 6, 28 };
        c.fill_rounded(track, 3, t.subtle);
        if (prob > 0) {
            const int h = track.height * prob / 100 < 4 ? 4 : track.height * prob / 100;
            c.fill_rounded({ track.x, track.bottom() - h, 6, h }, 3, blue);
        }
        char pct[8];
        std::snprintf(pct, sizeof(pct), "%d%%", prob);
        c.text({ cx - 30, r.y + 154, 60, 16 }, pct, mono10(), prob >= 60 ? blue : t.textDim, ui::AlignCenter | ui::AlignMiddle);
    }
}

void WeatherApp::tile(ui::Canvas& c, const Rect& r, const char* iconName, const char* label, const char* value, const char* unit,
                      const char* line) {
    const ui::Theme& t = ui::theme();
    c.fill_rounded(r, 12, t.window);
    c.frame(r, t.border, 1, 12);
    if (const ui::Image* im = icon(iconName, t.color("text/strong", t.text), 14)) c.image(*im, ui::Point { r.x + 15, r.y + 16 });
    c.text({ r.x + 35, r.y + 12, r.width - 50, 22 }, label, t.fontSmall(), t.text, ui::AlignLeft | ui::AlignMiddle);
    const int vw = mono17().width(value);
    c.text({ r.x + 15, r.y + 36, vw + 2, 24 }, value, mono17(), t.text, ui::AlignLeft | ui::AlignMiddle);
    c.text({ r.x + 15 + vw + 4, r.y + 40, 60, 20 }, unit, mono10(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    c.text({ r.x + 15, r.y + 62, r.width - 30, 18 }, line, t.fontSmall(), t.color("text/strong", t.text), ui::AlignLeft | ui::AlignMiddle);
}

void WeatherApp::paint_tiles(ui::Canvas& c, int x, int y, int w) {
    const int gap = 12;
    const int tw = (w - 2 * gap) / 3, th = 111;
    char v[24], line[96];
    // Wind.
    const double wind = fahrenheit_ ? gF.wind * 0.621371 : gF.wind;
    const double gusts = fahrenheit_ ? gF.gusts * 0.621371 : gF.gusts;
    std::snprintf(v, sizeof(v), "%d", static_cast<int>(wind + 0.5));
    std::snprintf(line, sizeof(line), "From the %s, gusts %d", compass(gF.windDir), static_cast<int>(gusts + 0.5));
    tile(c, { x, y, tw, th }, "wind", "Wind", v, fahrenheit_ ? "mph" : "km/h", line);
    // Humidity.
    char dew[16];
    deg(dew, sizeof(dew), gF.dew);
    std::snprintf(v, sizeof(v), "%d", static_cast<int>(gF.humidity + 0.5));
    std::snprintf(line, sizeof(line), "Dew point %s", dew);
    tile(c, { x + tw + gap, y, tw, th }, "droplet", "Humidity", v, "%", line);
    // UV index.
    const double uv = gF.dayUv[0];
    std::snprintf(v, sizeof(v), "%d", static_cast<int>(uv + 0.5));
    const char* level = uv < 3 ? "Low all day" : uv < 6 ? "Moderate at midday" : uv < 8 ? "High at midday" : uv < 11 ? "Very high at midday" : "Extreme at midday";
    tile(c, { x + 2 * (tw + gap), y, w - 2 * (tw + gap), th }, "sun", "UV index", v, "", level);
    // Pressure, and where it goes in three hours.
    const int now = now_index();
    const double later = now + 3 < gF.hourCount ? gF.hourPressure[now + 3] : gF.pressure;
    const double change = later - gF.pressure;
    std::snprintf(v, sizeof(v), "%d", static_cast<int>(gF.pressure + 0.5));
    const char* trend = change < -3 ? "Falling fast" : change < -0.7 ? "Falling slowly" : change > 3 ? "Rising fast" : change > 0.7 ? "Rising slowly" : "Steady";
    const int y2 = y + th + gap;
    tile(c, { x, y2, tw, th }, "gauge", "Pressure", v, "hPa", trend);
    // Sunrise and the daylight; sunset and how long until.
    const int rise = minutes_of(gF.sunrise[0]), set = minutes_of(gF.sunset[0]), nowMin = minutes_of(gF.now);
    copy_n(v, sizeof(v), gF.sunrise[0] + 11, 5);
    if (rise >= 0 && set > rise) std::snprintf(line, sizeof(line), "Daylight %d h %d min", (set - rise) / 60, (set - rise) % 60);
    else line[0] = '\0';
    tile(c, { x + tw + gap, y2, tw, th }, "sunrise", "Sunrise", v, "", line);
    copy_n(v, sizeof(v), gF.sunset[0] + 11, 5);
    if (nowMin >= 0 && set > nowMin) std::snprintf(line, sizeof(line), "In %d h %d min", (set - nowMin) / 60, (set - nowMin) % 60);
    else if (nowMin >= 0 && set >= 0) std::snprintf(line, sizeof(line), "%d h %d min ago", (nowMin - set) / 60, (nowMin - set) % 60);
    else line[0] = '\0';
    tile(c, { x + 2 * (tw + gap), y2, w - 2 * (tw + gap), th }, "sunset", "Sunset", v, "", line);
}

void WeatherApp::paint_days(ui::Canvas& c, const Rect& r) {
    const ui::Theme& t = ui::theme();
    c.fill_rounded(r, 12, t.window);
    c.frame(r, t.border, 1, 12);
    c.text({ r.x + 16, r.y + 10, 200, 22 }, "Next 10 days", t.fontSmallMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
    double lowest = 1e9, highest = -1e9;
    for (int d = 0; d < gF.dayCount; ++d) {
        if (gF.dayMin[d] < lowest) lowest = gF.dayMin[d];
        if (gF.dayMax[d] > highest) highest = gF.dayMax[d];
    }
    const double span = highest > lowest ? highest - lowest : 1;
    const int top = r.y + 36;
    const int rowH = (r.height - 36 - 8) / kDays;
    static const char* const kDay[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    const Color blue = t.color("app/blue", t.accent);
    for (int d = 0; d < gF.dayCount && d < kDays; ++d) {
        const int y = top + d * rowH;
        if (d) c.fill({ r.x + 16, y, r.width - 32, 1 }, t.divider);
        c.text({ r.x + 16, y, 60, rowH }, d == 0 ? "Today" : kDay[weekday_of(gF.dayDate[d])], t.font(), t.text, ui::AlignLeft | ui::AlignMiddle);
        const int code = static_cast<int>(gF.dayCode[d]);
        if (const ui::Image* im = icon(icon_for(code, true), icon_colour(code, true), 18)) c.image(*im, ui::Point { r.x + 76, y + (rowH - 18) / 2 });
        const int prob = static_cast<int>(gF.dayProb[d] + 0.5);
        if (prob >= 10) {
            char pct[8];
            std::snprintf(pct, sizeof(pct), "%d%%", prob);
            c.text({ r.x + 102, y, 40, rowH }, pct, mono11(), blue, ui::AlignLeft | ui::AlignMiddle);
        }
        char lo[16], hi[16];
        deg(lo, sizeof(lo), gF.dayMin[d]);
        deg(hi, sizeof(hi), gF.dayMax[d]);
        const Rect bar = { r.x + 186, y + rowH / 2 - 3, r.width - 186 - 56, 6 };
        c.text({ bar.x - 44, y, 36, rowH }, lo, mono12(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        c.text({ bar.right() + 8, y, 40, rowH }, hi, mono12(), t.text, ui::AlignLeft | ui::AlignMiddle);
        c.fill_rounded(bar, 3, t.subtle);
        const int a = bar.x + static_cast<int>((gF.dayMin[d] - lowest) / span * bar.width);
        const int b = bar.x + static_cast<int>((gF.dayMax[d] - lowest) / span * bar.width);
        c.fill_rounded({ a, bar.y, b - a < 6 ? 6 : b - a, 6 }, 3, blue);
        if (d == 0) {
            const int dot = bar.x + static_cast<int>((gF.temp - lowest) / span * bar.width);
            c.fill_circle({ dot, bar.y + 3 }, 4, t.window);
            c.fill_circle({ dot, bar.y + 3 }, 3, t.text);
        }
    }
}

void WeatherApp::on_paint(ui::Canvas& c, const Rect& dirty) {
    (void)dirty;
    const ui::Theme& t = ui::theme();
    const ui::Size s = client_size();
    c.fill({ 0, 0, s.width, s.height }, t.panel);
    paint_header(c);
    if (!gHavePlace) {
        c.text({ 0, s.height / 2 - 40, s.width, 24 }, "Choose a place to see its weather", semi18(), t.text, ui::AlignCenter | ui::AlignMiddle);
        c.text({ 0, s.height / 2 - 14, s.width, 20 }, "The forecast comes from Open-Meteo over the internet.", t.font(), t.textDim,
               ui::AlignCenter | ui::AlignMiddle);
        return;
    }
    if (!gF.valid) {
        const char* line = job_ == Job::Forecast ? "Getting the forecast\xE2\x80\xA6" : error_[0] ? error_ : "No forecast yet";
        c.text({ 0, s.height / 2 - 30, s.width, 24 }, line, semi18(), t.text, ui::AlignCenter | ui::AlignMiddle);
        return;
    }
    // Figma: the left column and the days, 351 wide, at the right.
    const int left = 24, gap = 21;
    const int daysW = 351;
    const int mainW = s.width - left - gap - daysW - 24;
    paint_now(c, { left, kHeader + 25, mainW, 217 });
    paint_hours(c, { left, kHeader + 25 + 217 + 16, mainW, 185 });
    paint_tiles(c, left, kHeader + 25 + 217 + 16 + 185 + 16, mainW);
    paint_days(c, { left + mainW + gap, kHeader + 25, daysW, s.height - kHeader - 25 - 24 });
}

// ---- input ----------------------------------------------------------------------------------

void WeatherApp::on_mouse_down(const ui::MouseEvent& m) {
    if (m.button != ui::MouseLeft || m.y >= kHeader) return;
    for (int i = 0; i < 2; ++i) {
        if (unit_rect(i).contains(m.x, m.y)) {
            fahrenheit_ = i == 1;
            char path[256];
            make_data_dir();
            data_path(path, sizeof(path), "units.txt");
            write_file(path, fahrenheit_ ? "F\n" : "C\n", 2);
            invalidate();
            return;
        }
    }
    if (refresh_rect().contains(m.x, m.y)) {
        fetch();
        return;
    }
    // The place: its name and the chevron.
    if (m.x < 600) sheet_.show();
}

bool WeatherApp::on_key_down(const ui::KeyEvent& key) {
    if ((key.ctrl() && key.key == std::KeyR) || key.key == std::KeyF5) {
        fetch();
        return true;
    }
    if (key.ctrl() && key.key == std::KeyL) {
        sheet_.show();
        return true;
    }
    return false;
}

int main(int, char**) {
    return ui::run<WeatherApp>({ .width = 1238, .height = 766, .title = "Weather" });
}
