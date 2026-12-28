// Settings' pages (plans/settings-app.md §4): the table of pages, the search
// index, and each page's builder. A builder lays its cards out top to
// bottom with the shell's helpers (heading, status, begin_card/row/end_card,
// button, select); changes apply at once and rebuild the page.
#include <ui/wallpaper.hpp>
#include <ui/notify.hpp>
#include <timezone.hpp>
#include "app.hpp"

#include <fcntl.h>
#include <instantos/accounts.h>
#include <instantos/clipboard.h>
#include <instantos/paths.h>
#include <instantos/settings.h>
#include <zandex/process.h>
#include <service_protocol.hpp>
#include <stdlib.h>
#include <ui/app.hpp>

namespace settings {

namespace {

// ---- system calls ------------------------------------------------------------------

std::uint64_t sys(std::Syscall number, std::uint64_t a = 0, std::uint64_t b = 0, std::uint64_t c = 0) {
    return _syscall_impl(static_cast<std::uint64_t>(number), a, b, c);
}

bool sys_failed(std::uint64_t result) { return result >= static_cast<std::uint64_t>(-4095); }

bool net_get(std::NetConfig* config) {
    *config = {};
    return !sys_failed(sys(std::Syscall::NetGetConfig, reinterpret_cast<std::uint64_t>(config), 0, 0));
}

bool net_set(std::NetConfig* config, std::uint64_t mode) {
    return !sys_failed(sys(std::Syscall::NetSetConfig, reinterpret_cast<std::uint64_t>(config), mode));
}

// The kernel's statfs (KernelStatfs in the kernel's syscall.hpp).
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

bool fs_stats(const char* path, FsStats* stats) {
    *stats = {};
    return !sys_failed(sys(std::Syscall::Statfs, reinterpret_cast<std::uint64_t>(path), 0,
                           reinterpret_cast<std::uint64_t>(stats))) &&
           stats->totalBlocks > 0;
}

std::uint64_t unix_ns() { return sys(std::Syscall::GetUnixTimeNs); }

// ---- dates ---------------------------------------------------------------------------

struct Civil {
    int year, month, day, weekday, hour, minute, second;
};

Civil civil(std::uint64_t ns) {
    const std::int64_t seconds = static_cast<std::int64_t>(ns / 1000000000ull);
    std::int64_t days = seconds / 86400;
    const std::int64_t rest = seconds % 86400;
    Civil c = {};
    c.hour = static_cast<int>(rest / 3600);
    c.minute = static_cast<int>(rest / 60 % 60);
    c.second = static_cast<int>(rest % 60);
    c.weekday = static_cast<int>((days + 4) % 7);   // 1970-01-01 was a Thursday; 0 Sunday
    days += 719468;
    const std::int64_t era = days / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    c.day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    c.month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    c.year = static_cast<int>(yoe + era * 400 + (c.month <= 2 ? 1 : 0));
    return c;
}

const char* const kWeekdays[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
const char* const kMonths[] = { "January", "February", "March", "April", "May", "June", "July",
                                "August", "September", "October", "November", "December" };

void append_2(char* out, std::size_t size, int value) {
    if (value < 10) append(out, size, "0");
    append_u64(out, size, static_cast<std::uint64_t>(value));
}

void time_text(char* out, std::size_t size, const Civil& c, bool seconds) {
    out[0] = '\0';
    append_2(out, size, c.hour);
    append(out, size, ":");
    append_2(out, size, c.minute);
    if (seconds) {
        append(out, size, ":");
        append_2(out, size, c.second);
    }
}

void date_text(char* out, std::size_t size, const Civil& c) {
    copy(out, size, kWeekdays[c.weekday]);
    append(out, size, " ");
    append_u64(out, size, static_cast<std::uint64_t>(c.day));
    append(out, size, " ");
    append(out, size, kMonths[c.month - 1]);
    append(out, size, " ");
    append_u64(out, size, static_cast<std::uint64_t>(c.year));
}

// ---- the system -------------------------------------------------------------------

// The root is not a disk: the live image (§3.12).
bool live_system() {
    static char mtab[4096];
    if (read_file("/etc/mtab", mtab, sizeof(mtab)) < 0) return true;
    return find_ci(mtab, "/dev/root / ") < 0;
}

const char* home_dir() {
    const char* home = getenv("HOME");
    return home && home[0] == '/' ? home : "/root";
}

bool spawn(const char* program, const char* a = nullptr, const char* b = nullptr) {
    const char* const argv[] = { program, a, b, nullptr };
    return std::spawn(program, argv) != fail;
}

std::Handle connect_service(const char* name) {
    for (int attempt = 0; attempt < 200; ++attempt) {
        const std::Handle handle = std::service_connect(name);
        if (handle != fail) return handle;
        std::yield();
    }
    return fail;
}

bool apply_background(const char* path) {
    const std::Handle compositor = connect_service(std::services::graphics_compositor::NAME);
    if (compositor == fail) return false;
    std::services::graphics_compositor::SetBackgroundRequest request = {};
    request.header.version = std::services::graphics_compositor::VERSION;
    request.header.opcode = static_cast<std::uint16_t>(std::services::graphics_compositor::Opcode::SetBackground);
    copy(request.path, sizeof(request.path), path);
    std::IPCMessage message = {};
    if (!std::services::encode_request(&message, request)) {
        std::close(compositor);
        return false;
    }
    std::services::graphics_compositor::SetBackgroundReply reply = {};
    std::uint64_t responseSize = 0;
    const std::uint64_t result = std::queue_request(compositor, &message, &reply, sizeof(reply), &responseSize);
    std::close(compositor);
    return result != fail && responseSize >= sizeof(reply) && reply.status == std::services::STATUS_OK;
}

// /etc/resolv.conf with these name servers, its other lines kept (as netcfg).
void write_resolver(const std::uint32_t* servers, int count) {
    static char old[1024];
    static char text[1200];
    read_file("/etc/resolv.conf", old, sizeof(old));
    text[0] = '\0';
    const char* line = old;
    while (*line) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        if (std::strncmp(line, "nameserver", 10) != 0 && end > line) {
            const std::size_t n = std::strlen(text);
            const std::size_t len = static_cast<std::size_t>(end - line);
            if (n + len + 2 < sizeof(text)) {
                std::memcpy(text + n, line, len);
                text[n + len] = '\n';
                text[n + len + 1] = '\0';
            }
        }
        line = *end ? end + 1 : end;
    }
    for (int i = 0; i < count; ++i) {
        append(text, sizeof(text), "nameserver ");
        append_ip(text, sizeof(text), servers[i]);
        append(text, sizeof(text), "\n");
    }
    write_file("/etc/resolv.conf", text);
}

// The name servers set by hand (/network.cfg "dns A B C"); their count.
int manual_dns(std::uint32_t* servers) {
    char text[256] = {};
    if (read_file("/network.cfg", text, sizeof(text)) <= 0 || std::strncmp(text, "dns", 3) != 0) return 0;
    int count = 0;
    const char* p = text + 3;
    while (*p && count < 3) {
        while (*p == ' ' || *p == '\t') ++p;
        char word[20] = {};
        int n = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && n < 19) word[n++] = *p++;
        while (*p && *p != ' ' && *p != '\n') ++p;
        if (n && parse_ip(word, &servers[count])) ++count;
        if (*p == '\n') break;
    }
    return count;
}

// "52:54:00:12:34:56"
void mac_text(char* out, std::size_t size, const std::uint8_t* mac) {
    const char* hex = "0123456789abcdef";
    out[0] = '\0';
    for (int i = 0; i < 6; ++i) {
        char part[4] = { hex[mac[i] >> 4], hex[mac[i] & 15], i < 5 ? ':' : '\0', '\0' };
        append(out, size, part);
    }
}

const char* theme_mode_path(char* out, std::size_t size) {
    copy(out, size, home_dir());
    append(out, size, "/.config/theme.json");
    return out;
}

}  // namespace

// ---- the pages ---------------------------------------------------------------------

namespace {
#define PAGE(id, title, parent, icon, description, build) { id, title, parent, icon, description, build, nullptr }
#define SOON(id, title, parent, icon, description, why) { id, title, parent, icon, description, nullptr, why }
using A = SettingsApp;
const PageInfo kPages[] = {
    PAGE("home", "Home", nullptr, "home", nullptr, &A::build_home),
    PAGE("search", "Search", "home", "search", nullptr, &A::build_search),
    PAGE("system", "System", nullptr, "monitor", nullptr, &A::build_category),
    PAGE("display", "Display", "system", "monitor", "Resolution, graphics", &A::build_display),
    PAGE("sound", "Sound", "system", "volume-2", "Output, volume, latency", &A::build_sound),
    SOON("notifications", "Notifications", "system", "bell", "Alerts from apps and the system",
         "Zandex has no notification service yet."),
    PAGE("power", "Power", "system", "power", "Restart, shut down", &A::build_power),
    PAGE("storage", "Storage", "system", "hard-drive", "Disks and how full they are", &A::build_storage),
    PAGE("clipboard", "Clipboard", "system", "clipboard", "Clipboard history (Super+V)", &A::build_clipboard),
    PAGE("about", "About", "system", "info", "Device specifications", &A::build_about),
    PAGE("network", "Network & internet", nullptr, "network", nullptr, &A::build_network),
    PAGE("ethernet", "Ethernet", "network", "network", "Address, DNS, adapter", &A::build_ethernet),
    PAGE("wifi", "Wi-Fi", "network", "wifi", "Wireless networks", &A::build_wifi),
    SOON("vpn", "VPN", "network", "shield", "Virtual private networks", "VPN support (WireGuard first) is planned."),
    SOON("proxy", "Proxy", "network", "globe", "Proxy server for apps", "Proxy settings aren't passed to apps yet."),
    PAGE("network-advanced", "Advanced network settings", "network", "sliders", "Properties, data usage, reset",
         &A::build_network_advanced),
    PAGE("devices", "Bluetooth & devices", nullptr, "bluetooth", nullptr, &A::build_devices),
    SOON("mouse", "Mouse", "devices", "mouse", "Pointer speed, buttons, scrolling",
         "The pointer's speed and buttons need settings in the input service."),
    SOON("keyboard", "Keyboard", "devices", "keyboard", "Repeat delay and rate",
         "The kernel's key repeat (500 ms, then every 33 ms) can't be changed yet."),
    SOON("usb", "USB", "devices", "plug", "Connected USB devices", "Listing USB devices needs a device list from the kernel."),
    PAGE("personalization", "Appearance", nullptr, "contrast", nullptr, &A::build_appearance),
    PAGE("background", "Background", "personalization", "image", "The desktop's picture", &A::build_background),
    PAGE("colors", "Colors", "personalization", "palette", "Light or dark mode, accent colour", &A::build_colors),
    SOON("fonts", "Fonts", "personalization", "type", "Installed fonts", "Installing fonts needs a font list service."),
    SOON("taskbar", "Taskbar", "personalization", "layout-grid", "Pinned apps, tray", "The taskbar's pins are fixed in this version."),
    PAGE("start", "Start", "personalization", "layout-grid", "Pinned apps, recent files", &A::build_start),
    PAGE("apps", "Apps", nullptr, "layout-grid", nullptr, &A::build_category),
    PAGE("installed-apps", "Installed apps", "apps", "layout-grid", "The apps in /Apps and ~/Apps", &A::build_apps),
    SOON("default-apps", "Default apps", "apps", "external-link", "Which app opens which file",
         "File types: text opens in Notepad, other files in Files, for now."),
    SOON("startup", "Startup", "apps", "reload", "Apps that start when you sign in", "There's no sign-in session yet."),
    PAGE("accounts", "Accounts", nullptr, "user", nullptr, &A::build_category),
    PAGE("your-info", "Your info", "accounts", "user", "Name, account type", &A::build_your_info),
    PAGE("signin", "Sign-in options", "accounts", "key", "Password, signing in automatically", &A::build_signin),
    PAGE("users", "Other users", "accounts", "users", "Add and remove people", &A::build_users),
    PAGE("time", "Time & language", nullptr, "clock", nullptr, &A::build_category),
    PAGE("datetime", "Date & time", "time", "clock", "Time sync, time zone", &A::build_datetime),
    SOON("language", "Language & region", "time", "globe", "Display language, formats",
         "Zandex is in English (United States) only for now."),
    SOON("typing", "Typing", "time", "keyboard", "Keyboard layouts", "The kernel types the US layout only for now."),
    PAGE("accessibility", "Accessibility", nullptr, "accessibility", nullptr, &A::build_accessibility),
    PAGE("visual-effects", "Visual effects", "accessibility", "sparkles", "Animation effects",
         &A::build_visual_effects),
    SOON("text-size", "Text size", "accessibility", "type", "Bigger text everywhere",
         "The UI library draws at one scale for now."),
    SOON("contrast", "Contrast themes", "accessibility", "moon", "High-contrast colours",
         "A high-contrast theme file is planned."),
    PAGE("privacy", "Privacy & security", nullptr, "shield", nullptr, &A::build_privacy),
    PAGE("screen-capture", "Screen capture", "privacy", "screen-share", "Apps that may see your screen",
         &A::build_screen_capture),
    SOON("firewall", "Firewall", "privacy", "shield", "Incoming connections",
         "A firewall is planned."),
    PAGE("update", "Updates", nullptr, "refresh", nullptr, &A::build_updates),
};
#undef PAGE
#undef SOON

const SearchEntry kSearch[] = {
#include "search_index.inc"
};
}  // namespace

const PageInfo* pages(int* count) {
    *count = sizeof(kPages) / sizeof(kPages[0]);
    return kPages;
}

const PageInfo* find_page(const char* id) {
    if (!id) return nullptr;
    // Other names it is asked by.
    if (std::strcmp(id, "apps-installed") == 0) id = "installed-apps";
    if (std::strcmp(id, "wallpaper") == 0) id = "background";
    for (const PageInfo& page : kPages) {
        if (std::strcmp(page.id, id) == 0) return &page;
    }
    return nullptr;
}

const SearchEntry* search_entries(int* count) {
    *count = sizeof(kSearch) / sizeof(kSearch[0]);
    return kSearch;
}

// ---- live state ------------------------------------------------------------------------

void SettingsApp::read_sound() {
    SoundInfo s = {};
    s.ok = ia_master(IA_KEEP, IA_KEEP, &s.reply) == IA_OK && s.reply.has_device;
    if (s.ok && s.reply.device != IA_KEEP) {
        ia_device_info info = {};
        if (ia_device(s.reply.device, &info) == IA_OK) copy(s.label, sizeof(s.label), info.label[0] ? info.label : info.name);
    }
    for (std::uint32_t slot = 0; slot < 8 && s.count < 8; ++slot) {
        ia_device_info info = {};
        const int status = ia_device(slot, &info);
        if (status == IA_ERR_NO_DEVICE) break;
        if (status != IA_OK || !info.present) continue;
        s.slots[s.count] = slot;
        copy(s.names[s.count], sizeof(s.names[0]), info.label[0] ? info.label : info.name);
        ++s.count;
    }
    sound_ = s;
}

void SettingsApp::set_volume(int volume, int mute) {
    ia_reply reply = {};
    ia_master(volume < 0 ? IA_KEEP : static_cast<std::uint32_t>(volume),
              mute < 0 ? IA_KEEP : static_cast<std::uint32_t>(mute), &reply);
    sound_.reply.master_volume = reply.master_volume;
    sound_.reply.master_mute = reply.master_mute;
}

// "1000 Mb/s, full duplex", or "" when the driver does not say.
static void link_speed_text(char* out, std::size_t size, const std::NetLinkInfo& l) {
    out[0] = '\0';
    if (!l.speedMbps) return;
    append_u64(out, size, l.speedMbps);
    append(out, size, " Mb/s");
    if (l.duplex <= 1) append(out, size, l.duplex ? ", full duplex" : ", half duplex");
}

void SettingsApp::read_network() {
    netOk_ = net_get(&net_);
    link_ = {};
    linkOk_ = !sys_failed(sys(std::Syscall::NetLinkInfo, 0, reinterpret_cast<std::uint64_t>(&link_)));
    hasMac_ = !sys_failed(sys(std::Syscall::NetGetMAC, reinterpret_cast<std::uint64_t>(mac_))) &&
              (mac_[0] | mac_[1] | mac_[2] | mac_[3] | mac_[4] | mac_[5]) != 0;
}

std::uint64_t SettingsApp::page_stamp() {
    const char* id = page_ ? page_->id : "";
    std::uint64_t stamp = 0;
    auto mix = [&stamp](std::uint64_t v) { stamp = stamp * 1099511628211ull ^ v; };
    const bool sound = !std::strcmp(id, "home") || !std::strcmp(id, "sound");
    const bool net = !std::strcmp(id, "home") || !std::strcmp(id, "network") || !std::strcmp(id, "ethernet") ||
                     !std::strcmp(id, "network-advanced") || !std::strcmp(id, "datetime");
    if (sound) {
        ia_reply r = {};
        const bool ok = ia_master(IA_KEEP, IA_KEEP, &r) == IA_OK;
        mix(ok);
        mix(r.master_volume);
        mix(r.master_mute);
        mix(r.device);
        mix(r.device_auto);
        mix(r.has_device);
        mix(r.streams);
        mix(r.latency_frames);
        // The apps the volume mixer lists.
        char playing[256] = {};
        is_get("audio.playing", playing, sizeof(playing));
        for (const char* c = playing; *c; ++c) mix(static_cast<unsigned char>(*c));
    }
    if (net) {
        std::NetConfig c = {};
        mix(net_get(&c));
        mix(c.generation);
        mix(c.linkUp);
    }
    if (!std::strcmp(id, "clipboard")) mix(ic_sequence());
    if (!std::strcmp(id, "start") || !std::strcmp(id, "background") || !std::strcmp(id, "screen-capture") ||
        !std::strcmp(id, "update")) {
        mix(static_cast<std::uint64_t>(is_sequence()));
    }
    if (!std::strcmp(id, "datetime")) mix(syncPid_);
    if (!std::strcmp(id, "display")) {
        std::FBInfo fb = {};
        std::fb_info(&fb);
        mix(fb.width);
        mix(fb.height);
    }
    return stamp;
}

void SettingsApp::page_tick() {
    if (clock_) clock_->invalidate();
    if (syncPid_) check_sync();
}

// ---- Home ----------------------------------------------------------------------------

namespace {
struct ThemeChoice;
ThemeChoice read_theme_choice();
bool save_theme_choice(const ThemeChoice& choice);
bool theme_is_dark();
void set_theme_dark(bool dark);

// Home (Figma "Screens · Settings", 01 Home): the device, four status tiles
// and Appearance, drawn as the frame draws them.
class HomeView : public ui::Control {
public:
    HomeView(ui::Control* parent, SettingsApp* app) : ui::Control(parent), app_(app) {}
    static constexpr int kHeight = 102 + 20 + 106 + 12 + 112 + 20 + 28 + 241;

protected:
    enum Part { None = -1, Rename, Properties, CleanUp, Volume, ThemeLight, ThemeDark, ThemeAuto, NightLight };
    SettingsApp* app_;
    int hover_ = None;
    bool dragging_ = false;

    int width() const { return bounds().width; }
    int half() const { return (width() - 12) / 2; }
    Rect device() const { return { 0, 0, width(), 102 }; }
    Rect tile(int i) const { return { (i % 2) * (half() + 12), 122 + (i / 2) * (106 + 12), half(), i < 2 ? 106 : 112 }; }
    Rect rename_button() const { return { width() - 17 - 99, 35, 99, 32 }; }
    Rect link_rect(int i, const char* label) const {
        const Rect r = tile(i);
        const int w = ui::theme().fontMedium().width(label) + 20;
        return i == 0 ? Rect { r.right() - 17 - w, r.y + 61, w, 28 } : Rect { r.right() - 17 - w, r.y + 19, w, 28 };
    }
    Rect track() const { const Rect r = tile(1); return { r.x + 17, r.y + 73, r.width - 68, 4 }; }
    Rect appearance() const { return { 0, 400, width(), 241 }; }
    Rect choice(int i) const {
        const Rect a = appearance();
        const int w = (a.width - 34 - 2 * 14) / 3;
        return { a.x + 17 + i * (w + 14), a.y + 17, w, 147 };
    }
    Rect night_toggle() const { const Rect a = appearance(); return { a.right() - 17 - 36, a.bottom() - 40, 36, 20 }; }

    int part_at(int x, int y) const {
        if (rename_button().contains(x, y)) return Rename;
        if (link_rect(0, "Properties").contains(x, y)) return Properties;
        if (link_rect(2, "Clean up").contains(x, y)) return CleanUp;
        const Rect tr = track();
        if (app_->sound_.ok && Rect { tr.x - 8, tr.y - 10, tr.width + 16, 24 }.contains(x, y)) return Volume;
        for (int i = 0; i < 3; ++i) {
            if (choice(i).contains(x, y)) return ThemeLight + i;
        }
        const Rect a = appearance();
        if (Rect { a.x, a.bottom() - 60, a.width, 60 }.contains(x, y)) return NightLight;
        return None;
    }

    void set_volume_at(int x) {
        const Rect tr = track();
        int v = (x - tr.x) * 100 / tr.width;
        v = v < 0 ? 0 : v > 100 ? 100 : v;
        ia_reply reply = {};
        if (ia_master(static_cast<std::uint32_t>(v), IA_KEEP, &reply) == IA_OK) app_->sound_.reply = reply;
        invalidate();
    }

    bool night_light() const {
        char key[96] = {};
        user_setting_key(key, sizeof(key), "display.night-light");
        return is_get_int(key, 0) != 0;
    }

    void mouse_move(const ui::MouseEvent& m) override {
        if (dragging_) {
            set_volume_at(m.x);
            return;
        }
        const int p = part_at(m.x, m.y);
        if (p != hover_) {
            hover_ = p;
            invalidate();
        }
    }
    void mouse_up(const ui::MouseEvent&) override { dragging_ = false; }
    void mouse_down(const ui::MouseEvent& m) override {
        if (m.button != ui::MouseLeft) return;
        switch (part_at(m.x, m.y)) {
        case Rename: app_->navigate("about"); break;
        case Properties: app_->navigate("ethernet"); break;
        case CleanUp: app_->navigate("storage"); break;
        case Volume:
            dragging_ = true;
            set_volume_at(m.x);
            break;
        case ThemeLight: set_theme_dark(false); break;
        case ThemeDark: set_theme_dark(true); break;
        case ThemeAuto: break;   // the schedule is not there yet
        case NightLight: {
            char key[96] = {};
            user_setting_key(key, sizeof(key), "display.night-light");
            is_set_int(key, night_light() ? 0 : 1);
            invalidate();
            break;
        }
        default: break;
        }
    }

    void chip(ui::Canvas& c, int right, int y, const char* iconName, const char* text, Color fill, Color ink) {
        draw_chip(c, right - chip_width(iconName, text), y, iconName, text, fill, ink);
    }
    void head(ui::Canvas& c, const Rect& r, const char* iconName, Color tileFill, Color glyph, const char* name) {
        const ui::Theme& t = ui::theme();
        c.fill_rounded(r, 12, t.window);
        c.frame(r, t.border, 1, 12);
        c.fill_rounded({ r.x + 17, r.y + 17, 32, 32 }, 8, tileFill);
        if (const ui::Image* i = icon(iconName, glyph, 16)) c.image(*i, ui::Point { r.x + 25, r.y + 25 });
        c.text({ r.x + 61, r.y + 23, r.width - 61 - 140, 20 }, name, semi13(), t.text);
    }
    void link(ui::Canvas& c, const Rect& r, const char* label, bool hover) {
        const ui::Theme& t = ui::theme();
        const Color ink = t.color("accent/soft-text", t.accent);
        if (hover) c.fill_rounded(r, 8, t.subtle);
        c.text({ r.x, r.y + 6, r.width - 20, 16 }, label, t.fontMedium(), ink);
        if (const ui::Image* i = icon("chevron-right", ink, 14)) c.image(*i, ui::Point { r.right() - 14, r.y + 7 });
    }

    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const Color strong = t.color("text/strong", t.text);
        // The device: a little picture of the desktop, its name, what it is,
        // the system's version; Rename.
        const Rect d = device();
        c.fill_rounded(d, 12, t.window);
        c.frame(d, t.border, 1, 12);
        const Rect pic = { 17, 17, 112, 68 };
        c.fill_rounded(pic, 8, t.color("wallpaper/base", t.canvas));
        const Rect win = { pic.x + 7, pic.y + 7, 65, 38 };
        c.fill_rounded(win, 4, t.window);
        c.frame(win, t.border, 1, 4);
        c.fill({ win.x + 1, win.y + 1, win.width - 2, 5 }, t.color("bg/chrome", t.canvas));
        c.fill_rounded({ win.x + 8, win.y + 12, 39, 4 }, 2, t.textDisabled);
        c.fill_rounded({ win.x + 8, win.y + 27, 14, 6 }, 2, t.accent);
        c.fill({ pic.x, pic.bottom() - 8, pic.width, 8 }, t.color("bg/chrome", t.canvas));
        c.fill({ pic.x, pic.bottom() - 8, pic.width, 1 }, t.border);
        char name[64] = {};
        if (is_get("device.name", name, sizeof(name)) <= 0 || !name[0]) copy(name, sizeof(name), "zandex");
        c.text({ 145, 19, width() - 145 - 140, 24 }, name, heading18(), t.text, ui::AlignLeft | ui::AlignMiddle, -0.27f);
        std::SysStatsInfo stats = {};
        std::sys_stats(&stats);
        char detail[160] = {};
        copy(detail, sizeof(detail), stats.cpuName[0] ? stats.cpuName : "Processor");
        // The processor's name without the padding some put in it.
        for (std::size_t n = std::strlen(detail); n > 0 && detail[n - 1] == ' '; --n) detail[n - 1] = '\0';
        append(detail, sizeof(detail), " \xC2\xB7 ");
        append_bytes(detail, sizeof(detail), stats.memTotalBytes);
        append(detail, sizeof(detail), " memory");
        c.text({ 145, 47, width() - 145 - 140, 16 }, detail, t.fontSmall(), strong);
        c.text({ 145, 67, width() - 145 - 140, 16 }, "Zandex 1.0", mono11(), t.textDim);
        const Rect rb = rename_button();
        c.fill_rounded(rb, t.radius, hover_ == Rename ? t.controlHover : t.subtle);
        c.frame(rb, t.border, 1, t.radius);
        if (const ui::Image* i = icon("pencil", t.text, 16)) c.image(*i, ui::Point { rb.x + 13, rb.y + 8 });
        c.text({ rb.x + 35, rb.y + 8, 60, 16 }, "Rename", t.fontMedium(), t.text);

        // The network: green while connected, its address, Properties.
        const SettingsApp::SoundInfo& snd = app_->sound_;
        const std::NetConfig& net = app_->net_;
        const bool connected = app_->netOk_ && net.linkUp && (net.flags & std::NetConfigUp);
        Rect r = tile(0);
        head(c, r, "network", connected ? t.successSoft : t.subtle, connected ? t.success : strong, "Ethernet");
        if (connected) chip(c, r.right() - 17, r.y + 22, "circle-check", "Connected", t.successSoft, t.success);
        else chip(c, r.right() - 17, r.y + 22, "alert", app_->netOk_ ? "Not connected" : "No adapter", t.warningSoft, t.warning);
        if (connected) {
            c.text({ r.x + 17, r.y + 67, 30, 16 }, "IPv4", t.fontSmall(), t.textDim);
            char ip[32] = {};
            append_ip(ip, sizeof(ip), net.address);
            c.text({ r.x + 49, r.y + 67, 160, 16 }, ip, mono12(), strong);
        }
        link(c, link_rect(0, "Properties"), "Properties", hover_ == Properties);
        // Sound: the output, what plays, the volume.
        r = tile(1);
        char label[96] = "Sound";
        if (snd.ok) {
            copy(label, sizeof(label), "Speakers \xC2\xB7 ");
            append(label, sizeof(label), snd.label);
        }
        head(c, r, "volume", t.subtle, strong, label);
        char playing[48] = {};
        if (snd.ok && snd.reply.streams) {
            append_u64(playing, sizeof(playing), snd.reply.streams);
            append(playing, sizeof(playing), snd.reply.streams == 1 ? " app playing" : " apps playing");
        } else {
            copy(playing, sizeof(playing), snd.ok ? "Nothing playing" : "No sound output");
        }
        c.text({ r.right() - 17 - 140, r.y + 25, 140, 16 }, playing, t.fontSmall(), t.textDim, ui::AlignRight | ui::AlignMiddle);
        const Rect tr = track();
        const int v = snd.ok ? static_cast<int>(snd.reply.master_volume) : 0;
        c.fill_rounded(tr, 2, t.border);
        if (snd.ok) {
            const int filled = tr.width * v / 100;
            if (filled > 0) c.fill_rounded({ tr.x, tr.y, filled, 4 }, 2, t.accent);
            c.fill_circle({ tr.x + filled, tr.y + 2 }, 8, t.accent);
            c.fill_circle({ tr.x + filled, tr.y + 2 }, 4, t.accentText);
        }
        char pct[8] = {};
        append_u64(pct, sizeof(pct), static_cast<std::uint64_t>(v));
        append(pct, sizeof(pct), "%");
        c.text({ r.right() - 17 - 40, r.y + 67, 40, 16 }, snd.ok ? pct : "\xE2\x80\x94", mono12(), strong, ui::AlignRight | ui::AlignMiddle);
        // Storage: a meter and what is free.
        r = tile(2);
        head(c, r, "hard-drive", t.subtle, strong, "Storage");
        link(c, link_rect(2, "Clean up"), "Clean up", hover_ == CleanUp);
        const Rect meter = { r.x + 17, r.y + 61, r.width - 34, 6 };
        c.fill_rounded(meter, 3, t.subtle);
        FsStats fs = {};
        if (fs_stats("/", &fs) && fs.totalBlocks) {
            const int used = static_cast<int>((fs.totalBlocks - fs.freeBlocks) * static_cast<std::uint64_t>(meter.width) / fs.totalBlocks);
            if (used > 0) c.fill_rounded({ meter.x, meter.y, used, 6 }, 3, t.accent);
            char freeText[32] = {}, totalText[32] = {};
            append_bytes(freeText, sizeof(freeText), fs.freeBlocks * fs.blockSize);
            append_bytes(totalText, sizeof(totalText), fs.totalBlocks * fs.blockSize);
            int x = r.x + 17;
            c.text({ x, r.y + 79, 120, 16 }, freeText, mono12(), strong);
            x += mono12().width(freeText) + 6;
            c.text({ x, r.y + 79, 60, 16 }, "free of", t.fontSmall(), t.textDim);
            x += t.fontSmall().width("free of") + 6;
            c.text({ x, r.y + 79, 120, 16 }, totalText, mono12(), strong);
        } else {
            c.text({ r.x + 17, r.y + 79, r.width - 34, 16 }, "The live image: nothing is on a disk", t.fontSmall(), t.textDim);
        }
        // The system's version (there are no updates to offer yet).
        r = tile(3);
        head(c, r, "refresh", t.accentSoft, t.color("accent/soft-text", t.accent), "Zandex 1.0");
        c.text({ r.x + 17, r.y + 67, r.width - 34, 16 }, "Updates come with the installer for now.", t.fontSmall(), strong);

        // Appearance: Light, Dark, Match sunset; Night light.
        c.text({ 0, 372, 300, 20 }, "Appearance", t.fontTitle(), t.text, ui::AlignLeft | ui::AlignMiddle, -0.07f);
        const Rect a = appearance();
        c.fill_rounded(a, 12, t.window);
        c.frame(a, t.border, 1, 12);
        const bool dark = theme_is_dark();
        static const char* const kNames[3] = { "Light", "Dark", "Match sunset" };
        for (int i = 0; i < 3; ++i) {
            const Rect ch = choice(i);
            const bool on = (i == 0 && !dark) || (i == 1 && dark);
            c.fill_rounded(ch, 10, on ? t.selection : t.window);
            c.frame(ch, on ? t.accent : t.border, on ? 2 : 1, 10);
            const Rect pv = { ch.x + 9, ch.y + 9, ch.width - 18, 90 };
            const Color lightBg = ui::rgb(0xdde3ec), darkBg = ui::rgb(0x0b0f17);
            c.fill_rounded(pv, 6, i == 1 ? darkBg : lightBg);
            if (i == 2) c.fill({ pv.x + pv.width / 2, pv.y, pv.width - pv.width / 2, pv.height }, darkBg);
            const Rect w = { pv.x + 12, pv.y + 12, pv.width * 2 / 3, 46 };
            c.fill_rounded(w, 4, i == 1 ? ui::rgb(0x141a25) : ui::rgb(0xffffff));
            c.fill_rounded({ w.x + 10, w.y + 10, w.width / 2, 4 }, 2, ui::rgb(0xa7aebb));
            c.fill_rounded({ w.x + 10, w.y + 26, 32, 8 }, 2, t.accent);
            // The radio and the name.
            const ui::Point dot = { ch.x + 18, ch.y + ch.height - 20 };
            c.fill_circle(dot, 9, on ? t.accent : t.borderControl);
            c.fill_circle(dot, on ? 4 : 8, on ? t.accentText : t.window);
            c.text({ ch.x + 36, ch.y + ch.height - 30, ch.width - 44, 20 }, kNames[i], t.font(), i == 2 ? t.textDim : t.text);
        }
        c.fill({ a.x + 1, a.bottom() - 60, a.width - 2, 1 }, t.divider);
        if (const ui::Image* i = icon("moon", strong, 16)) c.image(*i, ui::Point { a.x + 17, a.bottom() - 38 });
        c.text({ a.x + 45, a.bottom() - 48, 300, 20 }, "Night light", t.font(), t.text);
        c.text({ a.x + 45, a.bottom() - 28, 300, 16 }, "Warmer colours on the screen", t.fontSmall(), t.textDim);
        const bool nl = night_light();
        const Rect tg = night_toggle();
        c.text({ tg.x - 34, tg.y + 2, 26, 16 }, nl ? "On" : "Off", t.fontSmallMedium(), strong, ui::AlignRight | ui::AlignMiddle);
        c.fill_rounded(tg, 10, nl ? t.accent : t.subtle);
        if (!nl) c.frame(tg, t.borderControl, 1, 10);
        c.fill_circle({ nl ? tg.right() - 10 : tg.x + 10, tg.y + 10 }, 7, nl ? t.accentText : strong);
    }
};
}  // namespace

void SettingsApp::build_home() {
    const ui::Theme& t = ui::theme();
    read_sound();
    read_network();
    if (pageArg_[0]) {
        char line[120] = "There's no settings page called \xE2\x80\x9C";
        append(line, sizeof(line), pageArg_);
        append(line, sizeof(line), "\xE2\x80\x9D.");
        banner(line, "info", t.warningSoft, t.warningSoft, t.warning);
    }
    if (live_system()) {
        banner("You're running from the live image. Changes last until you restart.", "info", t.infoSoft, t.infoSoft,
               t.info);
    }
    HomeView* home = own(new HomeView(content(), this));
    home->set_bounds({ columnX_, y_, columnWidth_, HomeView::kHeight });
    y_ += HomeView::kHeight + 16;
}

// ---- category pages and "not available" ------------------------------------------------

void SettingsApp::build_category() {
    int count = 0;
    const PageInfo* all = pages(&count);
    begin_card();
    for (int i = 0; i < count; ++i) {
        const PageInfo& p = all[i];
        if (!p.parent || std::strcmp(p.parent, page_->id) != 0) continue;
        Row* r = row(p.icon, p.title, p.description);
        link(r, p.id);
        if (!p.build) r->set_value("Coming later");
    }
    end_card();
}

namespace {
// Figma Settings 05's device card: a 40 px tile, the name (SemiBold 13), its
// state, a button at the bottom right (the page adds it).
class DeviceCard : public Card {
public:
    DeviceCard(ui::Control* parent, const char* iconName, const char* name, const char* state)
        : Card(parent), icon_(iconName) {
        copy(name_, sizeof(name_), name);
        copy(state_, sizeof(state_), state);
    }

protected:
    void paint(ui::Canvas& c) override {
        Card::paint(c);
        const ui::Theme& t = ui::theme();
        c.fill_rounded({ 17, 17, 40, 40 }, 10, t.subtle);
        if (const ui::Image* i = icon(icon_, t.color("text/strong", t.text), 20)) c.image(*i, ui::Point { 27, 27 });
        c.text({ 17, 69, bounds().width - 34, 20 }, name_, semi13(), t.text);
        c.text({ 17, 91, bounds().width - 34, 16 }, state_, t.fontSmall(), t.textDim);
    }

private:
    const char* icon_;
    char name_[64] = {};
    char state_[64] = {};
};
}  // namespace

// Bluetooth & devices (Figma Settings 05): the devices in use as cards, adding
// one, the others. There's no Bluetooth stack yet: the switch is off and the
// cards are the wired devices Zandex drives.
void SettingsApp::build_devices() {
    const ui::Theme& t = ui::theme();
    header_toggle(false, false);
    read_sound();
    struct Device {
        const char* icon;
        char name[64];
        const char* state;
        const char* button;
        const char* page;
    };
    Device devices[3] = {
        { "keyboard", "Keyboard", "Connected \xC2\xB7 wired", "Settings", "keyboard" },
        { "mouse", "Pointer", "Connected \xC2\xB7 wired", "Settings", "mouse" },
        { "speaker", "Sound output", "No sound output found", "Sound", "sound" },
    };
    if (sound_.ok && sound_.label[0]) {
        copy(devices[2].name, sizeof(devices[2].name), sound_.label);
        devices[2].state = "Connected \xC2\xB7 audio";
    }
    const int w = (columnWidth_ - 24) / 3;
    for (int i = 0; i < 3; ++i) {
        DeviceCard* card = own(new DeviceCard(content(), devices[i].icon, devices[i].name, devices[i].state));
        card->set_bounds({ columnX_ + i * (w + 12), y_, i == 2 ? columnWidth_ - 2 * (w + 12) : w, 164 });
        ui::Button* b = own(new ui::Button(card, devices[i].button));
        const int bw = t.fontMedium().width(devices[i].button) + 26;
        b->set_bounds({ card->bounds().width - 17 - bw, 119, bw, 28 });
        const char* page = devices[i].page;
        b->on_click = [this, page] { navigate(page); };
    }
    y_ += 164 + 6;

    heading("Add a device");
    begin_card();
    Row* bt = row("bluetooth", "Bluetooth isn't available", "Zandex has no Bluetooth stack yet: plug devices in instead");
    bt->set_unavailable(true);
    end_card();

    // Other devices: the disks the kernel found.
    heading("Other devices");
    begin_card();
    static std::PartitionRecord parts[32];
    const std::uint64_t got = sys(std::Syscall::PartitionList, reinterpret_cast<std::uint64_t>(parts), 32);
    const int count = sys_failed(got) || got > 32 ? 0 : static_cast<int>(got);
    int disks = 0;
    for (std::uint32_t disk = 0; disk < 8; ++disk) {
        int n = 0;
        std::uint64_t bytes = 0;
        for (int i = 0; i < count; ++i) {
            if (parts[i].disk != disk) continue;
            ++n;
            bytes += parts[i].lengthByte;
        }
        if (!n) continue;
        char name[32] = "Disk ";
        append_u64(name, sizeof(name), disk + 1);
        char detail[96] = "Drive \xC2\xB7 ";
        append_u64(detail, sizeof(detail), static_cast<std::uint64_t>(n));
        append(detail, sizeof(detail), n == 1 ? " partition \xC2\xB7 " : " partitions \xC2\xB7 ");
        append_bytes(detail, sizeof(detail), bytes);
        Row* r = row("hard-drive", name, detail);
        link(r, "storage");
        ++disks;
    }
    if (!disks) {
        Row* none = row("hard-drive", "No disks", "The system runs from the live image");
        none->set_unavailable(true);
    }
    link(row("usb", "USB devices", "Drives, printers and other USB devices"), "usb");
    end_card();
}

// Updates (Figma Settings 09): the state of the system's update, what's new,
// the options. There's no update service yet: new versions come with the
// installer (instant-install --update); the page says so in the design's
// places and lists what this version brought.
namespace {
// update-manager's requests (zupdate.c): "VERB N", N above the last one.
void update_request(const char* verb) {
    char value[64];
    long long n = static_cast<long long>(unix_ns() / 1000000ull);
    char last[64] = {};
    if (is_get("update.request", last, sizeof(last)) > 0) {
        const char* sp = last;
        while (*sp && *sp != ' ') ++sp;
        if (!*sp) sp = nullptr;
        long long prev = 0;
        for (const char* c = sp ? sp + 1 : ""; *c >= '0' && *c <= '9'; ++c) prev = prev * 10 + (*c - '0');
        if (prev >= n) n = prev + 1;
    }
    copy(value, sizeof(value), verb);
    append(value, sizeof(value), " ");
    append_u64(value, sizeof(value), static_cast<std::uint64_t>(n));
    is_set("update.request", value);
}

void append_size(char* out, std::size_t size, long long bytes) {
    if (bytes >= 1024ll * 1024 * 1024) {
        append_u64(out, size, static_cast<std::uint64_t>(bytes / (1024ll * 1024 * 1024)));
        append(out, size, ".");
        append_u64(out, size, static_cast<std::uint64_t>(bytes % (1024ll * 1024 * 1024) * 10 / (1024ll * 1024 * 1024)));
        append(out, size, " GB");
    } else if (bytes >= 1024 * 1024) {
        append_u64(out, size, static_cast<std::uint64_t>(bytes / (1024 * 1024)));
        append(out, size, " MB");
    } else {
        append_u64(out, size, static_cast<std::uint64_t>((bytes + 1023) / 1024));
        append(out, size, " KB");
    }
}

const char* const kChannels[] = { "stable", "beta", "nightly", "alpha" };
const char* const kChannelNames[] = { "Stable", "Beta", "Nightly", "Alpha" };
}  // namespace

// Updates (plans/update-service.md): what update-manager says through the
// settings store, and what to ask it. Nothing downloads until someone asks;
// a downloaded update goes in at the next restart ("Restart now", or the
// power menu's "Update and restart").
void SettingsApp::build_updates() {
    const ui::Theme& t = ui::theme();
    char state[32] = {}, current[64] = {}, version[64] = {}, error[160] = {}, channel[16] = {};
    is_get("update.state", state, sizeof(state));
    is_get("update.current", current, sizeof(current));
    is_get("update.version", version, sizeof(version));
    is_get("update.error", error, sizeof(error));
    if (is_get("update.channel", channel, sizeof(channel)) <= 0) copy(channel, sizeof(channel), "alpha");
    const long long size = is_get_int("update.size", 0);
    const long long done = is_get_int("update.done", 0);
    const bool running = state[0] != 0;

    char headline[96] = {}, detail[192] = {};
    const char* chip = nullptr;
    const char* chipIcon = "info";
    Color chipFill = t.subtle, chipInk = t.textDim;
    const char* action = nullptr;      // the button's text
    const char* verb = nullptr;        // what it asks
    bool primary = false;
    int bar = -1;
    copy(headline, sizeof(headline), "Zandex ");
    append(headline, sizeof(headline), current[0] ? current : "");
    if (!running) {
        copy(detail, sizeof(detail), "The update service isn't running.");
    } else if (!std::strcmp(state, "checking")) {
        copy(detail, sizeof(detail), "Checking for updates\xE2\x80\xA6");
    } else if (!std::strcmp(state, "available")) {
        copy(headline, sizeof(headline), "Zandex ");
        append(headline, sizeof(headline), version);
        append(headline, sizeof(headline), " is available");
        copy(detail, sizeof(detail), "Download ");
        append_size(detail, sizeof(detail), size);
        append(detail, sizeof(detail), ", then restart to install it. You have ");
        append(detail, sizeof(detail), current);
        append(detail, sizeof(detail), ".");
        chip = "Update available", chipIcon = "download", chipFill = t.accentSoft, chipInk = t.accent;
        action = "Download", verb = "download", primary = true;
    } else if (!std::strcmp(state, "downloading")) {
        copy(headline, sizeof(headline), "Downloading Zandex ");
        append(headline, sizeof(headline), version);
        append_size(detail, sizeof(detail), done);
        append(detail, sizeof(detail), " of ");
        append_size(detail, sizeof(detail), size);
        bar = size > 0 ? static_cast<int>(done * 1000 / size) : 0;
        action = "Cancel", verb = "cancel";
    } else if (!std::strcmp(state, "ready") || !std::strcmp(state, "restarting")) {
        copy(headline, sizeof(headline), "Zandex ");
        append(headline, sizeof(headline), version);
        append(headline, sizeof(headline), " is ready");
        copy(detail, sizeof(detail), !std::strcmp(state, "restarting") ? "Restarting to install it\xE2\x80\xA6"
                                                                       : "It goes in when you restart. Save your work first.");
        chip = "Restart required", chipIcon = "refresh", chipFill = t.accentSoft, chipInk = t.accent;
        if (std::strcmp(state, "restarting")) action = "Restart now", verb = "restart", primary = true;
    } else if (!std::strcmp(state, "failed")) {
        copy(detail, sizeof(detail), error[0] ? error : "Something went wrong.");
        chip = "Couldn't update", chipIcon = "alert", chipFill = t.dangerSoft, chipInk = t.danger;
        action = "Try again", verb = "check";
    } else if (!std::strcmp(state, "none")) {
        copy(detail, sizeof(detail), "No releases in the ");
        append(detail, sizeof(detail), channel);
        append(detail, sizeof(detail), " channel yet.");
        action = "Check for updates", verb = "check";
    } else {
        copy(detail, sizeof(detail), !std::strcmp(state, "uptodate") ? "You're up to date." : "Check to see whether a newer Zandex is out.");
        if (!std::strcmp(state, "uptodate")) chip = "Up to date", chipIcon = "circle-check", chipFill = t.successSoft, chipInk = t.success;
        action = "Check for updates", verb = "check";
    }
    StatusCard* card = status("download", t.accentSoft, t.color("accent/soft-text", t.accent), headline, detail, 96);
    card->set_align_top(true);
    if (chip) card->set_chip(chipIcon, chip, chipFill, chipInk);
    if (bar >= 0) card->set_bar(bar);
    if (action) {
        ui::Button* b = own(new ui::Button(card, action));
        b->set_style(primary ? ui::Button::Style::Primary : ui::Button::Style::Standard);
        const int w = t.fontMedium().width(action) + 32;
        b->set_bounds({ columnWidth_ - 21 - w, 27, w, 32 });
        const char* asked = verb;
        b->on_click = [asked] { update_request(asked); };
        card->set_text_right(columnWidth_ - 21 - w - 16);
    }

    char notes[184] = {};
    if (is_get("update.notes", notes, sizeof(notes)) > 0 && notes[0] && version[0] && std::strcmp(version, current)) {
        char title[96] = "What\xE2\x80\x99s new in ";
        append(title, sizeof(title), version);
        heading(title);
        begin_card();
        row("sparkles", notes);
        end_card();
    }

    heading("Options");
    begin_card();
    Row* channelRow = row("refresh", "Release channel",
                          "Stable is tested longest; Beta, Nightly and Alpha come sooner and may break");
    ui::Select* channels = select(channelRow, 160);
    int chosen = 3;
    for (int i = 0; i < 4; ++i) {
        channels->add(kChannelNames[i]);
        if (!std::strcmp(channel, kChannels[i])) chosen = i;
    }
    channels->set_selected(chosen);
    channels->on_change = [this](int i) {
        is_set("update.channel", kChannels[i]);
        update_request("check");
        rebuild();
    };
    row("download", "Downloads", "Only when you ask: Zandex tells you when an update is out");
    row("rotate-ccw", "Going back", "If a new version doesn't start, Zandex offers to go back. Press F9 as it starts for more");
    Row* apps = row("package", "App updates from Store", "Store's Library lists the apps that have an update");
    button(apps, "Open Store")->on_click = [] {
        ui::AppManifest manifest = {};
        if (ui::find_app("Store", manifest)) spawn(manifest.launch);
    };
    end_card();

    // /config/update/history: "installed V from OLD", newest last.
    heading("Update history");
    begin_card();
    int shown = 0;
    const std::FileHandle file = std::open("/config/update/history", O_RDONLY);
    if (file != fail) {
        static char text[4096];
        const std::uint64_t got = std::read(file, text, sizeof(text) - 1);
        std::close(file);
        if (got != fail) {
            text[got] = '\0';
            // newest first: walk the lines from the end
            char* end = text + got;
            while (end > text && shown < 8) {
                while (end > text && (end[-1] == '\n')) *--end = '\0';
                char* start = end;
                while (start > text && start[-1] != '\n') --start;
                if (*start) {
                    const bool back = !std::strncmp(start, "went back", 9);
                    row(back ? "rotate-ccw" : "download", start);
                    ++shown;
                }
                end = start;
            }
        }
    }
    if (!shown) row("info", "No updates installed on this device yet");
    end_card();
}

namespace {
// Privacy & security's overview tile (Figma Settings 10): an icon, the name,
// a chip with the state.
class OverviewTile : public Card {
public:
    OverviewTile(ui::Control* parent, const char* iconName, const char* name, const char* chipIcon, const char* chip,
                 Color fill, Color ink)
        : Card(parent), icon_(iconName), chipIcon_(chipIcon), fill_(fill), ink_(ink) {
        copy(name_, sizeof(name_), name);
        copy(chip_, sizeof(chip_), chip);
    }

protected:
    void paint(ui::Canvas& c) override {
        Card::paint(c);
        const ui::Theme& t = ui::theme();
        if (const ui::Image* i = icon(icon_, t.color("text/strong", t.text), 20)) c.image(*i, ui::Point { 17, 17 });
        c.text({ 17, 47, bounds().width - 34, 20 }, name_, semi13(), t.text);
        draw_chip(c, 17, 77, chipIcon_, chip_, fill_, ink_);
    }

private:
    const char* icon_;
    const char* chipIcon_;
    char name_[48] = {};
    char chip_[48] = {};
    Color fill_;
    Color ink_;
};
}  // namespace

// Privacy & security (Figma Settings 10): the overview, app permissions,
// recent access.
void SettingsApp::build_privacy() {
    const ui::Theme& t = ui::theme();
    ac_account me = {};
    const bool known = ac_me(&me) == 0;
    // The overview: what protects this device today.
    char password[48] = {};
    const char* pwIcon = "circle-check";
    Color pwFill = t.successSoft, pwInk = t.success;
    if (!known || (me.flags & AC_NO_PASSWORD)) {
        copy(password, sizeof(password), "No password");
        pwIcon = "alert";
        pwFill = t.warningSoft;
        pwInk = t.warning;
    } else if (me.password_changed_unix) {
        const std::uint64_t now = unix_ns() / 1000000000ull;
        const std::uint64_t days = now > me.password_changed_unix ? (now - me.password_changed_unix) / 86400 : 0;
        copy(password, sizeof(password), "Set ");
        if (days == 0) {
            append(password, sizeof(password), "today");
        } else if (days < 60) {
            append_u64(password, sizeof(password), days);
            append(password, sizeof(password), days == 1 ? " day ago" : " days ago");
        } else {
            append_u64(password, sizeof(password), days / 30);
            append(password, sizeof(password), " months ago");
        }
    } else {
        copy(password, sizeof(password), "Set");
    }
    struct Tile {
        const char* icon;
        const char* name;
        const char* chipIcon;
        const char* chip;
        Color fill, ink;
    } tiles[4] = {
        { "shield-check", "Firewall", "minus-circle", "Not yet", t.subtle, t.textDim },
        { "lock", "Disk encryption", "minus-circle", "Not yet", t.subtle, t.textDim },
        { "key", "Password", pwIcon, password, pwFill, pwInk },
        { "refresh", "Security updates", "info", "With the installer", t.subtle, t.textDim },
    };
    const int w = (columnWidth_ - 36) / 4;
    for (int i = 0; i < 4; ++i) {
        OverviewTile* tile = own(new OverviewTile(content(), tiles[i].icon, tiles[i].name, tiles[i].chipIcon, tiles[i].chip,
                                                  tiles[i].fill, tiles[i].ink));
        tile->set_bounds({ columnX_ + i * (w + 12), y_, i == 3 ? columnWidth_ - 3 * (w + 12) : w, 116 });
    }
    y_ += 116 + 6;

    heading("App permissions");
    begin_card();
    Row* camera = row("camera", "Camera", "No camera support yet");
    camera->set_unavailable(true);
    toggle(camera, false)->set_enabled(false);
    Row* mic = row("mic", "Microphone", "Recording isn't supported yet");
    mic->set_unavailable(true);
    toggle(mic, false)->set_enabled(false);
    Row* location = row("map-pin", "Location", "No apps allowed");
    location->set_unavailable(true);
    toggle(location, false)->set_enabled(false);
    Row* screen = row("screen-share", "Screen capture", "Apps you let see your screen");
    link(screen, "screen-capture");
    // Notifications: banners on or off (the centre keeps every one).
    char key[96];
    user_key(key, sizeof(key), "notifications.banners");
    const bool banners = is_get_int(key, 1) != 0;
    char apps[48] = {};
    {
        char prefix[96];
        ui::notify_key(prefix, sizeof(prefix), "");
        static char lines[8192];
        const int n = is_list(prefix, lines, sizeof(lines));
        static char seen[16][40];
        int count = 0;
        for (const char* line = lines; n > 0 && *line;) {
            const char* end = line;
            while (*end && *end != '\n') ++end;
            const char* eq = line;
            while (eq < end && *eq != '=') ++eq;
            if (eq - line > 4 && std::memcmp(eq - 4, ".app", 4) == 0 && eq + 1 < end) {
                char name[40] = {};
                std::size_t m = static_cast<std::size_t>(end - eq - 1);
                if (m >= sizeof(name)) m = sizeof(name) - 1;
                std::memcpy(name, eq + 1, m);
                bool dup = false;
                for (int i = 0; i < count; ++i) dup = dup || std::strcmp(seen[i], name) == 0;
                if (!dup && count < 16) copy(seen[count++], sizeof(seen[0]), name);
            }
            line = *end ? end + 1 : end;
        }
        if (count == 0) copy(apps, sizeof(apps), "No app has sent one yet");
        else {
            append_u64(apps, sizeof(apps), static_cast<std::uint64_t>(count));
            append(apps, sizeof(apps), count == 1 ? " app" : " apps");
        }
    }
    Row* notifications = row("bell", "Notifications", banners ? apps : "No banners: they wait in the notification centre");
    toggle(notifications, banners)->on_change = [this](bool on) {
        char k[96];
        user_key(k, sizeof(k), "notifications.banners");
        is_set_int(k, on ? 1 : 0);
        rebuild();
    };
    end_card();

    heading("Recent access");
    begin_card();
    Row* none = row("eye", "Nothing to show", "No app has used the camera, microphone or location");
    none->set_unavailable(true);
    end_card();

}

void SettingsApp::build_unavailable() {
    const ui::Theme& t = ui::theme();
    char headline[96] = {};
    copy(headline, sizeof(headline), page_->title);
    append(headline, sizeof(headline), " isn't available yet");
    status(page_->icon, t.subtle, t.textDim, headline, page_->unavailable ? page_->unavailable : "", 96);
    if (page_->parent) {
        begin_card();
        const PageInfo* parent = find_page(page_->parent);
        Row* r = row("back", parent ? parent->title : "Back", "What there is today");
        link(r, page_->parent);
        end_card();
    }
}

// ---- System › Display --------------------------------------------------------------------

namespace {
// Figma Settings 02: the displays as tiles on a stage, the one chosen in the
// accent; Identify puts each display's number large on it for a moment.
class DisplayStage : public ui::Control {
public:
    DisplayStage(ui::Control* parent, int w, int h) : ui::Control(parent), modeW_(w), modeH_(h) {}
    void set_flash(bool on) {
        flash_ = on;
        invalidate();
    }

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const Rect all = { 0, 0, bounds().width, bounds().height };
        c.fill_rounded(all, 8, t.canvas);
        int w = 200;
        int h = modeW_ > 0 ? w * modeH_ / modeW_ : 124;
        if (h > 124) {
            h = 124;
            w = modeH_ > 0 ? h * modeW_ / modeH_ : 200;
        }
        const Rect m = { (all.width - w) / 2, (all.height - h) / 2, w, h };
        c.fill_rounded(m, 6, t.accentSoft);
        c.frame(m, t.accent, 2, 6);
        const Color ink = t.color("accent/soft-text", t.accent);
        if (flash_) {
            c.text(m, "1", heading48(), ink, ui::AlignCenter | ui::AlignMiddle);
            return;
        }
        c.text({ m.x, m.y + m.height / 2 - 21, m.width, 20 }, "1", t.fontTitle(), ink, ui::AlignCenter | ui::AlignMiddle);
        c.text({ m.x, m.y + m.height / 2 + 1, m.width, 16 }, "Built-in", t.fontSmall(), t.textDim,
               ui::AlignCenter | ui::AlignMiddle);
    }

private:
    int modeW_;
    int modeH_;
    bool flash_ = false;
};

// The sizes offered, those that fit the display (its own always first).
struct Resolution {
    std::uint32_t width, height;
};
const Resolution kResolutions[] = {
    { 3840, 2160 }, { 3440, 1440 }, { 2560, 1600 }, { 2560, 1440 }, { 2560, 1080 }, { 1920, 1200 }, { 1920, 1080 },
    { 1680, 1050 }, { 1600, 900 },  { 1440, 900 },  { 1366, 768 },  { 1280, 1024 }, { 1280, 800 },  { 1280, 720 },
    { 1152, 864 },  { 1024, 768 },  { 1024, 576 },
};

void resolution_text(char* out, std::size_t size, const Resolution& r, const char* times) {
    out[0] = '\0';
    append_u64(out, size, r.width);
    append(out, size, times);
    append_u64(out, size, r.height);
}

void user_display_key(char* out, std::size_t size, const char* key) { user_setting_key(out, size, key); }
}  // namespace

namespace {
void store_resolution(const char* value) {
    if (value[0]) is_set("display.resolution", value);
    else is_delete("display.resolution");
}
}  // namespace

// The compositor follows the setting: it starts again at the new size, the
// windows kept. The old one comes back after 15 s without an answer.
void SettingsApp::try_resolution(const char* value) {
    char now[sizeof(oldResolution_)] = {};
    if (is_get("display.resolution", now, sizeof(now)) < 0) now[0] = '\0';
    if (std::strcmp(now, value) == 0) return;
    copy(oldResolution_, sizeof(oldResolution_), now);
    resolutionPending_ = true;
    revertSeconds_ = 15;
    if (revertTimer_) kill_timer(revertTimer_);
    revertTimer_ = set_timer(1000);
    ask("Keep these display settings?", "The old resolution comes back in 15 s unless you keep this one.", "Keep changes",
        "Revert", [this](int choice) {
            resolutionPending_ = false;
            if (choice != 0) store_resolution(oldResolution_);
            rebuild();
        });
    store_resolution(value);
}

void SettingsApp::build_display() {
    const ui::Theme& t = ui::theme();
    std::FBInfo fb = {};
    std::fb_info(&fb);

    // The arrangement: the stage, Identify, how the displays are used.
    Card* arrangement = own(new Card(content()));
    arrangement->set_bounds({ columnX_, y_, columnWidth_, 240 });
    DisplayStage* stage = own(new DisplayStage(arrangement, static_cast<int>(fb.width), static_cast<int>(fb.height)));
    stage->set_bounds({ 21, 21, columnWidth_ - 42, 150 });
    ui::Button* identify = own(new ui::Button(arrangement, "Identify"));
    identify->set_bounds({ 21, 187, 74, 32 });
    identify->on_click = [this, stage] {
        stage->set_flash(true);
        identifyStage_ = stage;
        if (identifyTimer_) kill_timer(identifyTimer_);
        identifyTimer_ = set_timer(2000, false);
    };
    ui::Select* use = own(new ui::Select(arrangement));
    use->add("Show only on 1").set_selected(0);
    use->set_enabled(false);   // one display: nothing to extend or duplicate
    use->set_bounds({ 103, 187, 240, 32 });
    y_ += 240 + 6;

    heading("Display 1 \xC2\xB7 Built-in");
    begin_card();
    // Brightness: the desktop dims what it draws (no backlight control yet).
    Row* brightness = row("sun", "Brightness");
    char key[96] = {};
    user_display_key(key, sizeof(key), "display.brightness");
    long b = is_get_int(key, 100);
    b = b < 30 ? 30 : b > 100 ? 100 : b;
    ui::Label* pct = own(new ui::Label(brightness));
    pct->set_font(&t.fontSmall());
    pct->set_color(t.color("text/strong", t.text));
    pct->set_align(ui::AlignRight | ui::AlignMiddle);
    place_right(brightness, pct, 34, 16);
    char text[8] = {};
    append_u64(text, sizeof(text), static_cast<std::uint64_t>(b));
    append(text, sizeof(text), "%");
    pct->set_text(text);
    ui::Slider* level = own(new ui::Slider(brightness));
    level->set_range(30, 100).set_value(static_cast<int>(b));
    place_right(brightness, level, 236, 20);
    level->on_change = [pct](int v) {
        char k[96] = {};
        user_display_key(k, sizeof(k), "display.brightness");
        is_set_int(k, v);
        char s[8] = {};
        append_u64(s, sizeof(s), static_cast<std::uint64_t>(v));
        append(s, sizeof(s), "%");
        pct->set_text(s);
    };
    std::DisplayModesInfo modes = {};
    if (std::syscall_failed(std::display(std::DisplayCommand::Modes, reinterpret_cast<std::uint64_t>(&modes)))) modes = {};
    Row* resolution = row("monitor", "Resolution",
                          modes.maxWidth ? "Smaller sizes make everything larger, and less sharp"
                                         : "This display's size can't be changed here");
    ui::Select* res = select(resolution, 240);
    if (modes.maxWidth) {
        const auto add = [this, res, &fb](Resolution r, bool own) {
            char label[48];
            resolution_text(label, sizeof(label), r, " \xC3\x97 ");
            if (own) append(label, sizeof(label), " (Recommended)");
            res->add(label);
            resolutions_[resolutionCount_][0] = r.width;
            resolutions_[resolutionCount_][1] = r.height;
            if (r.width == fb.width && r.height == fb.height) res->set_selected(resolutionCount_);
            ++resolutionCount_;
        };
        resolutionCount_ = 0;
        add({ modes.maxWidth, modes.maxHeight }, true);
        bool listed = fb.width == modes.maxWidth && fb.height == modes.maxHeight;
        for (const Resolution& r : kResolutions) {
            if (r.width > modes.maxWidth || r.height > modes.maxHeight ||
                (r.width == modes.maxWidth && r.height == modes.maxHeight)) continue;
            if (r.width == fb.width && r.height == fb.height) listed = true;
            add(r, false);
        }
        if (!listed) add({ fb.width, fb.height }, false);   // (set by hand)
        res->on_change = [this](int i) {
            char value[24] = {};   // the display's own: nothing kept, so another monitor gets its own too
            if (i > 0) resolution_text(value, sizeof(value), { resolutions_[i][0], resolutions_[i][1] }, "x");
            try_resolution(value);
        };
    } else {
        char mode[32];
        resolution_text(mode, sizeof(mode), { fb.width, fb.height }, " \xC3\x97 ");
        res->add(mode).set_selected(0);
        res->set_enabled(false);
    }
    Row* scale = row("zoom-in", "Scale", "Text, apps and other items");
    ui::Select* sc = select(scale, 200);
    sc->add("100%").set_selected(0);
    Row* refresh = row("activity", "Refresh rate");
    ui::Select* hz = select(refresh, 200);
    hz->add("60 Hz").set_selected(0);
    // Night light: warmer colours, as Quick settings turns it on.
    key[0] = '\0';
    user_display_key(key, sizeof(key), "display.night-light");
    const bool night = is_get_int(key, 0) != 0;
    Row* nl = row("moon", "Night light", night ? "On until you turn it off" : "Warmer colours on the screen");
    ui::Switch* sw = toggle(nl, night);
    sw->on_change = [this](bool on) {
        char k[96] = {};
        user_display_key(k, sizeof(k), "display.night-light");
        is_set_int(k, on ? 1 : 0);
        rebuild();
    };
    Row* hdr = row("contrast", "HDR", "This display does not support HDR");
    hdr->set_unavailable(true);
    ui::Switch* off = toggle(hdr, false);
    off->set_enabled(false);
    end_card();

    heading("Graphics");
    begin_card();
    Row* presentation = row("layers", "Presentation", "How the desktop reaches the screen; applies when it starts again");
    ui::Select* s = select(presentation, 220);
    s->add("Automatic").add("Software (copy)").add("Page flip").add("GPU (OpenGL)");
    char cfg[32] = {};
    read_file("/display.cfg", cfg, sizeof(cfg));
    int current = 0;
    if (find_ci(cfg, "software") == 0) current = 1;
    else if (find_ci(cfg, "flip") == 0) current = 2;
    else if (find_ci(cfg, "gl") == 0) current = 3;
    s->set_selected(current);
    s->on_change = [this](int i) {
        const char* const values[] = { "auto\n", "software\n", "flip\n", "gl\n" };
        if (!write_file("/display.cfg", values[i])) {
            copy(saveError_, sizeof(saveError_), "Couldn't save /display.cfg: the live image has no disk to keep it on.");
        } else {
            saveError_[0] = '\0';
        }
        rebuild();
    };
    end_card();
    if (saveError_[0]) note(saveError_, t.danger);
}

// ---- System › Sound -------------------------------------------------------------------------

namespace {
// The volume mixer's name and tile for a program that plays.
struct MixerApp {
    const char* program;
    const char* name;
    const char* icon;
    std::uint32_t color;
};
const MixerApp kMixerApps[] = {
    { "music", "Music", "music", 0xc0473d },
    { "netsurf", "Browser", "globe", 0x13848a },
    { "browser", "Browser", "globe", 0x13848a },
    { "play", "Player", "speaker", 0x3c4454 },
    { "terminal", "Terminal", "terminal", 0x3c4454 },
};

struct ProgramName {
    char s[32];
};

void mixer_key(char* out, std::size_t size, const char* app) {
    copy(out, size, "audio.app.");
    append(out, size, app);
}
}  // namespace

void SettingsApp::build_sound() {
    const ui::Theme& t = ui::theme();
    const Color strong = t.color("text/strong", t.text);
    read_sound();

    // Output: each device, the one in use with its volume.
    heading("Output");
    begin_card();
    if (sound_.count == 0) {
        Row* none = row("volume-x", "No sound output found", "Plug in speakers or headphones, or check that audio-manager runs");
        none->set_unavailable(true);
    }
    for (int i = 0; i < sound_.count; ++i) {
        const bool current = sound_.ok && sound_.reply.device == sound_.slots[i];
        char detail[96] = {};
        if (current) {
            copy(detail, sizeof(detail), sound_.reply.device_auto ? "Automatic \xC2\xB7 " : "Chosen \xC2\xB7 ");
            append(detail, sizeof(detail), sound_.reply.streams ? "playing" : sound_.reply.master_mute ? "muted" : "idle");
        } else {
            copy(detail, sizeof(detail), "Not in use");
        }
        Row* r = row(nullptr, sound_.names[i], detail);
        r->set_radio(current ? 1 : 0);
        const std::uint32_t slot = sound_.slots[i];
        r->on_click = [this, slot] {
            ia_reply reply = {};
            ia_set_device(slot, &reply);
            rebuild();
        };
        if (!current) continue;
        ui::Label* pct = own(new ui::Label(r));
        pct->set_font(&t.fontSmall());
        pct->set_color(strong);
        pct->set_align(ui::AlignRight | ui::AlignMiddle);
        place_right(r, pct, 34, 16);
        char text[8] = {};
        append_u64(text, sizeof(text), sound_.reply.master_volume);
        append(text, sizeof(text), "%");
        pct->set_text(text);
        volumeText_ = pct;
        volume_ = own(new ui::Slider(r));
        volume_->set_range(0, 100).set_value(static_cast<int>(sound_.reply.master_volume));
        place_right(r, volume_, 216, 20);
        volume_->on_change = [this](int v) {
            set_volume(v, v > 0 && sound_.reply.master_mute ? 0 : -1);
            char s2[8] = {};
            append_u64(s2, sizeof(s2), static_cast<std::uint64_t>(v));
            append(s2, sizeof(s2), "%");
            if (volumeText_) volumeText_->set_text(s2);
        };
        volume_->on_release = [this](int) { rebuild(); };
        const bool muted = sound_.reply.master_mute != 0;
        ui::Button* mute = own(new ui::Button(r, ""));
        mute->set_style(ui::Button::Style::Ghost);
        mute->set_icon(icon(muted ? "volume-x" : "volume", strong, 16));
        place_right(r, mute, 32, 32);
        mute->on_click = [this, muted] {
            set_volume(-1, muted ? 0 : 1);
            rebuild();
        };
    }
    end_card();

    // Input: no capture path yet.
    heading("Input");
    begin_card();
    Row* mic = row("mic", "Microphone", "Recording isn't supported yet");
    mic->set_unavailable(true);
    ui::Select* none = select(mic, 180);
    none->add("None").set_selected(0);
    none->set_enabled(false);
    Row* noise = row("headphones", "Noise suppression", "Filters fans and keyboard clicks");
    noise->set_unavailable(true);
    toggle(noise, false)->set_enabled(false);
    end_card();

    // The volume mixer: every app that plays, at its own level.
    heading_link("Volume mixer", "Reset")->on_click = [this] {
        is_delete_prefix("audio.app.");
        rebuild();
    };
    begin_card();
    char playing[256] = {};
    is_get("audio.playing", playing, sizeof(playing));
    int apps = 0;
    for (char* p = playing; *p;) {
        char* comma = p;
        while (*comma && *comma != ',') ++comma;
        const bool last = !*comma;
        *comma = '\0';
        if (*p) {
            const MixerApp* known = nullptr;
            for (const MixerApp& m : kMixerApps) {
                if (std::strcmp(m.program, p) == 0) known = &m;
            }
            char name[40] = {};
            if (known) {
                copy(name, sizeof(name), known->name);
            } else {
                copy(name, sizeof(name), p);
                if (name[0] >= 'a' && name[0] <= 'z') name[0] = static_cast<char>(name[0] - 'a' + 'A');
            }
            Row* r = row(nullptr, name, nullptr, 48);
            r->set_tile(known ? known->icon : "volume", known ? ui::rgb(known->color) : strong);
            char key[64] = {};
            mixer_key(key, sizeof(key), p);
            const long level = is_get_int(key, 100);
            ui::Label* pct = own(new ui::Label(r));
            pct->set_font(&t.fontSmall());
            pct->set_color(strong);
            pct->set_align(ui::AlignRight | ui::AlignMiddle);
            place_right(r, pct, 34, 16);
            char text[8] = {};
            append_u64(text, sizeof(text), static_cast<std::uint64_t>(level));
            append(text, sizeof(text), "%");
            pct->set_text(text);
            ui::Slider* slider = own(new ui::Slider(r));
            slider->set_range(0, 100).set_value(static_cast<int>(level));
            place_right(r, slider, 276, 20);
            ProgramName program = {};
            copy(program.s, sizeof(program.s), p);
            slider->on_change = [pct, program](int v) {
                char k[64] = {};
                mixer_key(k, sizeof(k), program.s);
                is_set_int(k, v);
                char s2[8] = {};
                append_u64(s2, sizeof(s2), static_cast<std::uint64_t>(v));
                append(s2, sizeof(s2), "%");
                pct->set_text(s2);
            };
            ++apps;
        }
        if (last) break;
        p = comma + 1;
    }
    if (!apps) {
        Row* quiet = row("volume", "Nothing is playing", "Apps appear here while they play sound");
        quiet->set_unavailable(true);
    }
    end_card();

    heading("Advanced");
    begin_card();
    Row* latency = row("layers", "Output latency", "Lower values react faster but can crackle on a busy system");
    ui::Select* l = select(latency, 220);
    l->add("Low (30 ms)").add("Balanced (70 ms)").add("Safe (120 ms)");
    const int ms = sound_.ok ? static_cast<int>(sound_.reply.latency_frames / 48) : 70;
    int pick = ms <= 45 ? 0 : ms <= 95 ? 1 : 2;
    if (ms != 30 && ms != 70 && ms != 120 && sound_.ok) {
        char custom[32] = "Custom (";
        append_u64(custom, sizeof(custom), static_cast<std::uint64_t>(ms));
        append(custom, sizeof(custom), " ms)");
        l->add(custom);
        pick = 3;
    }
    l->set_selected(pick);
    l->set_enabled(sound_.ok);
    l->on_change = [this](int i) {
        const std::uint32_t values[] = { 30, 70, 120, 70 };
        ia_reply reply = {};
        ia_set_latency(values[i], &reply);
        rebuild();
    };
    end_card();
}

// ---- System › Power -------------------------------------------------------------------------

void SettingsApp::build_power() {
    begin_card();
    Row* restart = row("reload", "Restart", "Closes every app and starts Zandex again");
    button(restart, "Restart")->on_click = [this] {
        ask("Restart now?", live_system() ? "Changes on the live system are lost when you restart." : "Every app closes.",
            "Restart", "Cancel", [](int choice) {
                if (choice == 0) std::reboot(std::RebootMode::Restart);
            });
    };
    Row* off = row("power", "Shut down", "Closes every app and turns the computer off");
    button(off, "Shut down", ui::Button::Style::Danger)->on_click = [this] {
        ask("Shut down now?", live_system() ? "Changes on the live system are lost when you shut down." : "Every app closes.",
            "Shut down", "Cancel", [](int choice) {
                if (choice == 0) std::reboot(std::RebootMode::PowerOff);
            });
    };
    end_card();
    heading("Power options");
    begin_card();
    unavailable(row("power", "Power mode"), "Coming in a future update: it needs CPU and GPU power states");
    unavailable(row("monitor", "Screen off after"), "Coming in a future update");
    unavailable(row("moon", "Sleep after"), "Coming in a future update: Zandex doesn't sleep yet");
    end_card();
}

// ---- System › Storage -----------------------------------------------------------------------

void SettingsApp::build_storage() {
    const ui::Theme& t = ui::theme();
    FsStats root = {};
    if (fs_stats("/", &root)) {
        char detail[96] = {};
        append_bytes(detail, sizeof(detail), root.freeBlocks * root.blockSize);
        append(detail, sizeof(detail), " free of ");
        append_bytes(detail, sizeof(detail), root.totalBlocks * root.blockSize);
        StatusCard* card = status("hard-drive", t.accentSoft, t.accent, "System disk", detail, 104);
        card->set_bar(static_cast<int>((root.totalBlocks - root.freeBlocks) * 1000 / root.totalBlocks));
    } else {
        status("hard-drive", t.subtle, t.textDim, "Running from the live image",
               "Nothing is kept on a disk: install Zandex to keep your files", 96);
    }
    heading("Disks & volumes");
    static char mtab[4096];
    read_file("/etc/mtab", mtab, sizeof(mtab));
    begin_card();
    int shown = 0;
    const char* line = mtab;
    while (*line) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        // device dir type opts ...
        char fields[4][96] = {};
        int f = 0;
        const char* p = line;
        while (p < end && f < 4) {
            while (p < end && *p == ' ') ++p;
            int n = 0;
            while (p < end && *p != ' ' && n < 95) fields[f][n++] = *p++;
            while (p < end && *p != ' ') ++p;
            if (n) ++f;
        }
        line = *end ? end + 1 : end;
        if (f < 4) continue;
        const char* dir = fields[1];
        const char* type = fields[2];
        // Disks only: what has blocks and is not a RAM file system.
        if (!std::strcmp(type, "ramfs") || !std::strcmp(type, "devfs") || !std::strcmp(type, "initrd") ||
            !std::strcmp(type, "dirfs") || !std::strcmp(type, "tmpfs")) {
            continue;
        }
        FsStats fs = {};
        if (!fs_stats(dir, &fs)) continue;
        char title[128] = {};
        if (!std::strcmp(dir, "/")) {
            copy(title, sizeof(title), "System disk (/)");
        } else {
            const char* name = dir;
            for (const char* q = dir; *q; ++q) {
                if (*q == '/' && q[1]) name = q + 1;
            }
            copy(title, sizeof(title), name);
            append(title, sizeof(title), " (");
            append(title, sizeof(title), dir);
            append(title, sizeof(title), ")");
        }
        char desc[160] = {};
        copy(desc, sizeof(desc), type);
        append(desc, sizeof(desc), " \xC2\xB7 ");
        append_bytes(desc, sizeof(desc), fs.freeBlocks * fs.blockSize);
        append(desc, sizeof(desc), " free of ");
        append_bytes(desc, sizeof(desc), fs.totalBlocks * fs.blockSize);
        if (!std::strncmp(fields[3], "ro", 2)) append(desc, sizeof(desc), " \xC2\xB7 read-only");
        Row* r = row("hard-drive", title, desc);
        // The folder to open (kept in the row's title: the part in brackets).
        static char dirs[16][96];
        if (shown < 16) {
            copy(dirs[shown], sizeof(dirs[0]), dir);
            const char* path = dirs[shown];
            button(r, "Open")->on_click = [path] {
                ui::AppManifest manifest;
                if (ui::find_app("Files", manifest)) spawn(manifest.launch, path);
            };
        }
        ++shown;
    }
    if (shown == 0) {
        unavailable(row("hard-drive", "No disks"), "Nothing from a disk is mounted");
    }
    end_card();
}

// ---- System › Clipboard ---------------------------------------------------------------------

void SettingsApp::build_clipboard() {
    static ic_entry entries[25];
    const std::int64_t count = ic_list(entries, 25);
    begin_card();
    Row* history = row("clipboard", "Clipboard history", "Super+V shows the last 25 things you copied");
    char items[32] = {};
    append_u64(items, sizeof(items), static_cast<std::uint64_t>(count > 0 ? count : 0));
    append(items, sizeof(items), count == 1 ? " item" : " items");
    history->set_value(items);
    Row* clear = row("clipboard", "Clear clipboard data", "Forgets everything copied, also what is on the clipboard now");
    ui::Button* b = button(clear, "Clear");
    b->set_enabled(count > 0);
    b->on_click = [this] {
        ic_clear();
        rebuild();
    };
    Row* shots = row("image", "Screenshots", "PrintScreen puts the picture on the clipboard too");
    shots->set_value("Always");
    end_card();
}

// ---- Privacy & security › Screen capture ----------------------------------------------------

// The compositor asks the first time an app wants to see the screen and keeps
// the answer per account as capture.allow.<app id> = "1 Name" / "0 Name".
void SettingsApp::build_screen_capture() {
    const ui::Theme& t = ui::theme();
    static char ids[16][48];
    char prefix[96] = {};
    user_key(prefix, sizeof(prefix), "capture.allow.");
    static char lines[4096];
    const int listed = is_list(prefix, lines, sizeof(lines));
    note("The first time an app wants to see your screen (to share or record it), Zandex asks you. "
         "Your answers are kept here; an app you remove is asked again next time.", t.textDim);
    begin_card();
    int count = 0;
    const std::size_t plen = std::strlen(prefix);
    for (const char* line = lines; listed > 0 && *line && count < 16;) {
        const char* end = line;
        while (*end && *end != '\n') ++end;
        const char* eq = line;
        while (eq < end && *eq != '=') ++eq;
        if (eq < end && static_cast<std::size_t>(eq - line) > plen) {
            std::size_t n = static_cast<std::size_t>(eq - line) - plen;
            if (n >= sizeof(ids[0])) n = sizeof(ids[0]) - 1;
            std::memcpy(ids[count], line + plen, n);
            ids[count][n] = '\0';
            const bool allowed = eq[1] == '1';
            char name[64] = {};
            const char* from = eq + 1 < end && eq[2] == ' ' ? eq + 3 : nullptr;
            if (from && from < end) {
                std::size_t m = static_cast<std::size_t>(end - from);
                if (m >= sizeof(name)) m = sizeof(name) - 1;
                std::memcpy(name, from, m);
            } else {
                copy(name, sizeof(name), ids[count]);
            }
            Row* r = row("screen-share", name, allowed ? "Can see your screen" : "Can't see your screen");
            const int index = count;
            ui::Button* forget = button(r, "Remove", ui::Button::Style::Ghost);
            forget->on_click = [this, index] {
                char key[96] = {};
                char raw[96] = "capture.allow.";
                append(raw, sizeof(raw), ids[index]);
                user_key(key, sizeof(key), raw);
                is_delete(key);
                rebuild();
            };
            ui::Select* s = select(r, 160);
            s->add("Allowed").add("Not allowed");
            s->set_selected(allowed ? 0 : 1);
            s->on_change = [this, index](int i) {
                char key[96] = {};
                char raw[96] = "capture.allow.";
                append(raw, sizeof(raw), ids[index]);
                user_key(key, sizeof(key), raw);
                char value[64] = {};
                is_get(key, value, sizeof(value));
                value[0] = i == 0 ? '1' : '0';
                is_set(key, value);
                rebuild();
            };
            ++count;
        }
        line = *end ? end + 1 : end;
    }
    if (count == 0) {
        Row* none = row("screen-share", "No app has asked yet");
        none->set_value("");
    }
    end_card();
    if (count > 0) {
        begin_card();
        Row* all = row("circle-x", "Remove all", "Every app is asked again the next time");
        button(all, "Remove all")->on_click = [this] {
            char key[96] = {};
            user_key(key, sizeof(key), "capture.allow.");
            is_delete_prefix(key);
            rebuild();
        };
        end_card();
    }
}

// ---- System › About -------------------------------------------------------------------------

void SettingsApp::build_about() {
    const ui::Theme& t = ui::theme();
    std::SysStatsInfo stats = {};
    std::sys_stats(&stats);
    std::FBInfo fb = {};
    std::fb_info(&fb);
    status("info", t.accentSoft, t.accent, "Zandex", "Development build", 96);
    heading("Device specifications");
    begin_card();
    char cpu[96] = {};
    copy(cpu, sizeof(cpu), stats.cpuName[0] ? stats.cpuName : "Unknown processor");
    row(nullptr, "Processor")->set_value(cpu);
    char cores[32] = {};
    append_u64(cores, sizeof(cores), stats.cpuCount);
    append(cores, sizeof(cores), stats.cpuCount == 1 ? " CPU" : " CPUs");
    row(nullptr, "CPUs")->set_value(cores);
    char ram[32] = {};
    append_bytes(ram, sizeof(ram), stats.memTotalBytes);
    append(ram, sizeof(ram), " usable");
    row(nullptr, "Installed RAM")->set_value(ram);
    char screen[48] = {};
    append_u64(screen, sizeof(screen), fb.width);
    append(screen, sizeof(screen), " \xC3\x97 ");
    append_u64(screen, sizeof(screen), fb.height);
    append(screen, sizeof(screen), " (UEFI GOP)");
    row(nullptr, "Display")->set_value(screen);
    row(nullptr, "Boot mode")->set_value("UEFI");
    char uptime[48] = {};
    const std::uint64_t minutes = stats.uptimeNs / 60000000000ull;
    append_u64(uptime, sizeof(uptime), minutes / 60);
    append(uptime, sizeof(uptime), " h ");
    append_u64(uptime, sizeof(uptime), minutes % 60);
    append(uptime, sizeof(uptime), " min");
    row(nullptr, "Up for")->set_value(uptime);
    row(nullptr, "Where settings are kept")
        ->set_value(is_persistent() ? "/config/settings.conf" : "In memory until the restart (the live image)");
    Row* copyRow = row("copy", "Copy device specifications", "Puts all of the above on the clipboard as text");
    button(copyRow, "Copy")->on_click = [this] {
        std::SysStatsInfo s = {};
        std::sys_stats(&s);
        std::FBInfo f = {};
        std::fb_info(&f);
        char text[512] = "Zandex (development build)\nProcessor: ";
        append(text, sizeof(text), s.cpuName);
        append(text, sizeof(text), "\nCPUs: ");
        append_u64(text, sizeof(text), s.cpuCount);
        append(text, sizeof(text), "\nInstalled RAM: ");
        append_bytes(text, sizeof(text), s.memTotalBytes);
        append(text, sizeof(text), "\nDisplay: ");
        append_u64(text, sizeof(text), f.width);
        append(text, sizeof(text), " x ");
        append_u64(text, sizeof(text), f.height);
        append(text, sizeof(text), "\nBoot mode: UEFI\n");
        ic_set_text(text, std::strlen(text));
        flash("Copy device specifications");
    };
    end_card();
    heading("Related");
    begin_card();
    link(row("hard-drive", "Storage", "Disks and how full they are"), "storage");
    link(row("network", "Network & internet", "Adapter, address, DNS"), "network");
    end_card();
}

// ---- Network & internet -------------------------------------------------------------------

namespace {
void network_status(char* headline, std::size_t hs, char* detail, std::size_t ds, bool ok, const std::NetConfig& n,
                    bool* connected) {
    *connected = false;
    detail[0] = '\0';
    if (!ok) {
        copy(headline, hs, "No network adapter found");
        copy(detail, ds, "Zandex knows e1000, rtl8169, virtio-net, vmxnet3, PCnet and USB CDC-ECM");
    } else if (!n.linkUp) {
        copy(headline, hs, "Not connected");
        copy(detail, ds, "The cable is unplugged");
    } else if (!(n.flags & std::NetConfigUp)) {
        copy(headline, hs, "Getting an address\xE2\x80\xA6");
        copy(detail, ds, "Asking the network's DHCP server");
    } else {
        *connected = true;
        copy(headline, hs, "Connected \xC2\xB7 Ethernet");
        append_ip(detail, ds, n.address);
        append(detail, ds, (n.flags & std::NetConfigDhcp) ? " \xC2\xB7 automatic (DHCP)" : " \xC2\xB7 set by hand");
    }
}
}  // namespace

void SettingsApp::build_network() {
    const ui::Theme& t = ui::theme();
    read_network();
    char headline[96], detail[128];
    bool connected = false;
    network_status(headline, sizeof(headline), detail, sizeof(detail), netOk_, net_, &connected);
    status("network", connected ? t.successSoft : t.subtle, connected ? t.success : t.textDim, headline, detail, 78);
    begin_card();
    Row* ethernet = row("network", "Ethernet", "Address, DNS, adapter");
    link(ethernet, "ethernet");
    ethernet->set_value(!netOk_ ? "No adapter" : connected ? "Connected" : "Not connected");
    Row* wifi = row("wifi", "Wi-Fi", "No adapter: Zandex has no Wi-Fi driver yet");
    link(wifi, "wifi");
    unavailable(row("shield", "VPN"), "Coming in a future update");
    unavailable(row("globe", "Proxy"), "Coming in a future update");
    link(row("sliders", "Advanced network settings", "Properties, data usage, network reset"), "network-advanced");
    end_card();
}

// Network › Wi-Fi (Figma Settings 04): the network in use with its chip, the
// networks around, known networks. Zandex has no Wi-Fi driver yet: the page
// says so in the same places.
void SettingsApp::build_wifi() {
    const ui::Theme& t = ui::theme();
    header_toggle(false, false);
    StatusCard* card = status("wifi-off", t.subtle, t.color("text/strong", t.text), "No Wi-Fi adapter",
                              "Zandex has no Wi-Fi driver yet", 78);
    card->set_chip("minus-circle", "Unavailable", t.subtle, t.textDim);
    card->set_detail_mono(true);
    ui::Button* ethernet = own(new ui::Button(card, "Use Ethernet"));
    const int w = t.fontMedium().width("Use Ethernet") + 26;
    ethernet->set_bounds({ columnWidth_ - 17 - w, 23, w, 32 });
    ethernet->on_click = [this] { navigate("ethernet"); };
    card->set_text_right(columnWidth_ - 17 - w - 16);

    ui::Button* rescan = heading_link("Other networks", "Rescan", "refresh");
    rescan->set_enabled(false);
    begin_card();
    Row* none = row("wifi-off", "No networks found", "Networks appear here once there's an adapter to scan with");
    none->set_unavailable(true);
    end_card();
    y_ += 14;
    begin_card();
    Row* known = row("key", "Known networks", "0 saved");
    known->set_unavailable(true);
    Row* hidden = row("plus", "Add a hidden network");
    hidden->set_unavailable(true);
    end_card();
}

bool SettingsApp::apply_static(std::uint32_t address, std::uint32_t netmask, std::uint32_t gateway) {
    std::NetConfig c = net_;
    c.address = address;
    c.netmask = netmask;
    c.gateway = gateway;
    return net_set(&c, std::NetConfigStatic);
}

void SettingsApp::build_ethernet() {
    const ui::Theme& t = ui::theme();
    read_network();
    char headline[96], detail[128];
    bool connected = false;
    network_status(headline, sizeof(headline), detail, sizeof(detail), netOk_, net_, &connected);
    if (netOk_) {
        copy(headline, sizeof(headline), connected ? "Connected" : net_.linkUp ? "Getting an address\xE2\x80\xA6" : "Not connected");
        copy(detail, sizeof(detail), "Driver ");
        append(detail, sizeof(detail), linkOk_ && link_.driver[0] ? link_.driver : net_.device[0] ? net_.device : "unknown");
        char speed[48];
        if (linkOk_) link_speed_text(speed, sizeof(speed), link_);
        if (linkOk_ && speed[0]) {
            append(detail, sizeof(detail), " \xC2\xB7 ");
            append(detail, sizeof(detail), speed);
        }
        if (hasMac_) {
            char mac[24];
            mac_text(mac, sizeof(mac), mac_);
            append(detail, sizeof(detail), " \xC2\xB7 ");
            append(detail, sizeof(detail), mac);
        }
        if (!net_.linkUp) append(detail, sizeof(detail), " \xC2\xB7 cable unplugged");
    }
    StatusCard* card = status("network", connected ? t.successSoft : t.subtle, connected ? t.success : t.textDim,
                              netOk_ ? "Ethernet" : headline, detail, 78);
    if (netOk_) {
        card->set_detail_mono(true);
        if (connected) card->set_chip("circle-check", "Connected", t.successSoft, t.success);
        else card->set_chip("alert", net_.linkUp ? "Getting an address" : "Not connected", t.warningSoft, t.warning);
    }
    if (!netOk_) return;
    ui::Button* copyDetails = own(new ui::Button(card, "Copy details"));
    copyDetails->set_icon(icon("copy", t.text, 16));
    copyDetails->set_bounds({ columnWidth_ - 17 - 132, 23, 132, 32 });
    copyDetails->on_click = [this] {
        char text[512] = "Ethernet\nDriver: ";
        append(text, sizeof(text), linkOk_ && link_.driver[0] ? link_.driver : net_.device);
        char speed[48];
        if (linkOk_) link_speed_text(speed, sizeof(speed), link_);
        if (linkOk_ && speed[0]) {
            append(text, sizeof(text), "\nSpeed: ");
            append(text, sizeof(text), speed);
        }
        if (hasMac_) {
            char mac[24];
            mac_text(mac, sizeof(mac), mac_);
            append(text, sizeof(text), "\nMAC: ");
            append(text, sizeof(text), mac);
        }
        append(text, sizeof(text), "\nIPv4: ");
        append_ip(text, sizeof(text), net_.address);
        append(text, sizeof(text), "/");
        append_u64(text, sizeof(text), static_cast<std::uint64_t>(prefix_length(net_.netmask)));
        append(text, sizeof(text), "\nGateway: ");
        append_ip(text, sizeof(text), net_.gateway);
        append(text, sizeof(text), "\n");
        ic_set_text(text, std::strlen(text));
    };
    card->set_text_right(columnWidth_ - 160);

    // IP assignment.
    const bool dhcp = (net_.flags & std::NetConfigDhcp) != 0;
    const bool up = (net_.flags & std::NetConfigUp) != 0;
    begin_card();
    Row* ip = row("network", "IP assignment");
    ip->set_value(!up ? "None" : dhcp ? "Automatic (DHCP)" : "Manual");
    button(ip, editingIp_ ? "Cancel" : "Edit")->on_click = [this, dhcp] {
        editingIp_ = !editingIp_;
        formError_[0] = '\0';
        manualIp_ = !dhcp && (net_.flags & std::NetConfigUp);
        if (editingIp_) {
            ipText_[0] = gatewayText_[0] = '\0';
            if (net_.flags & std::NetConfigUp) {
                append_ip(ipText_, sizeof(ipText_), net_.address);
                append(ipText_, sizeof(ipText_), "/");
                append_u64(ipText_, sizeof(ipText_), static_cast<std::uint64_t>(prefix_length(net_.netmask)));
                if (net_.gateway) append_ip(gatewayText_, sizeof(gatewayText_), net_.gateway);
            }
        }
        rebuild();
    };
    if (!editingIp_) {
        Row* address = row(nullptr, "IPv4 address");
        address->set_indent(true);
        char text[48] = {};
        if (up) {
            append_ip(text, sizeof(text), net_.address);
            append(text, sizeof(text), " / ");
            append_u64(text, sizeof(text), static_cast<std::uint64_t>(prefix_length(net_.netmask)));
        } else {
            copy(text, sizeof(text), "None");
        }
        address->set_value(text);
        Row* gw = row(nullptr, "Gateway");
        gw->set_indent(true);
        char gwText[24] = {};
        if (up && net_.gateway) append_ip(gwText, sizeof(gwText), net_.gateway);
        else copy(gwText, sizeof(gwText), "None");
        gw->set_value(gwText);
        if (dhcp) {
            char lease[128] = "From ";
            append_ip(lease, sizeof(lease), net_.dhcpServer);
            if (net_.leaseSeconds != 0xFFFFFFFFu) {
                append(lease, sizeof(lease), " \xC2\xB7 expires in ");
                const std::uint32_t minutes = net_.leaseRemaining / 60;
                if (minutes >= 120) {
                    append_u64(lease, sizeof(lease), minutes / 60);
                    append(lease, sizeof(lease), " h");
                } else {
                    append_u64(lease, sizeof(lease), minutes);
                    append(lease, sizeof(lease), " min");
                }
            }
            Row* l = row(nullptr, "Lease", lease);
            l->set_indent(true);
            button(l, "Renew")->on_click = [this] {
                std::NetConfig c = net_;
                net_set(&c, std::NetConfigDhcpRenew);
                rebuild();
            };
        }
    } else {
        Row* mode = row(nullptr, "Assign the address");
        mode->set_indent(true);
        ui::Select* how = select(mode, 220);
        how->add("Automatic (DHCP)").add("Manual");
        how->set_selected(manualIp_ ? 1 : 0);
        how->on_change = [this](int i) {
            manualIp_ = i == 1;
            rebuild();
        };
        if (manualIp_) {
            Row* a = row(nullptr, "IP address and prefix", "e.g. 192.168.1.20/24");
            a->set_indent(true);
            ui::TextBox* box = at_right(a, own(new ui::TextBox(a)), 240, 36);
            box->set_text(ipText_);
            box->set_placeholder("192.168.1.20/24");
            box->on_change = [this](const char* text) { copy(ipText_, sizeof(ipText_), text); };
            Row* g = row(nullptr, "Gateway", "Leave it empty for none");
            g->set_indent(true);
            ui::TextBox* gbox = at_right(g, own(new ui::TextBox(g)), 240, 36);
            gbox->set_text(gatewayText_);
            gbox->set_placeholder("192.168.1.1");
            gbox->on_change = [this](const char* text) { copy(gatewayText_, sizeof(gatewayText_), text); };
            if (formError_[0]) box->set_error(true);
        }
        Row* actions = row(nullptr, formError_[0] ? formError_ : "");
        actions->set_indent(true);
        if (formError_[0]) actions->set_unavailable(true);
        ui::Button* save = button(actions, "Save", ui::Button::Style::Primary);
        save->on_click = [this] {
            formError_[0] = '\0';
            if (!manualIp_) {
                std::NetConfig c = net_;
                net_set(&c, std::NetConfigDhcpStart);
                editingIp_ = false;
                rebuild();
                return;
            }
            // address/prefix (§8: four octets, no leading zeros; a prefix of
            // 1-32; the gateway on the same network).
            char addr[24] = {};
            int prefix = 24;
            const char* slash = ipText_;
            while (*slash && *slash != '/') ++slash;
            const std::size_t n = static_cast<std::size_t>(slash - ipText_);
            if (n == 0 || n >= sizeof(addr)) {
                copy(formError_, sizeof(formError_), "Type an address such as 192.168.1.20/24");
                rebuild();
                return;
            }
            std::memcpy(addr, ipText_, n);
            if (*slash == '/') {
                prefix = 0;
                for (const char* p = slash + 1; *p; ++p) {
                    if (*p < '0' || *p > '9' || prefix > 32) { prefix = -1; break; }
                    prefix = prefix * 10 + (*p - '0');
                }
            }
            std::uint32_t address = 0, gateway = 0;
            if (!parse_ip(addr, &address)) {
                copy(formError_, sizeof(formError_), "The address isn't four numbers from 0 to 255");
            } else if (prefix < 1 || prefix > 32) {
                copy(formError_, sizeof(formError_), "The prefix length is a number from 1 to 32");
            } else if (gatewayText_[0] && !parse_ip(gatewayText_, &gateway)) {
                copy(formError_, sizeof(formError_), "The gateway isn't four numbers from 0 to 255");
            } else if (gateway && (gateway & netmask_of(prefix)) != (address & netmask_of(prefix))) {
                copy(formError_, sizeof(formError_), "The gateway isn't on the same network as the address");
            } else if (prefix < 31 && ((address & ~netmask_of(prefix)) == 0 ||
                                       (address & ~netmask_of(prefix)) == ~netmask_of(prefix))) {
                copy(formError_, sizeof(formError_), "That is the network's own or broadcast address");
            }
            if (formError_[0]) {
                rebuild();
                return;
            }
            // Applied, then kept only when confirmed (§3.9).
            revertTo_ = net_;
            if (!apply_static(address, netmask_of(prefix), gateway)) {
                copy(formError_, sizeof(formError_), "The kernel refused it (only root can change the network)");
                rebuild();
                return;
            }
            editingIp_ = false;
            revertSeconds_ = 15;
            if (revertTimer_) kill_timer(revertTimer_);
            revertTimer_ = set_timer(1000);
            ask("Keep these network settings?", "Your address changes back in 15 s unless you keep it.", "Keep changes",
                "Revert", [this](int choice) {
                    if (choice != 0) {
                        std::NetConfig old = revertTo_;
                        if (old.flags & std::NetConfigDhcp) net_set(&old, std::NetConfigDhcpStart);
                        else if (old.flags & std::NetConfigUp) net_set(&old, std::NetConfigStatic);
                        else net_set(&old, std::NetConfigDhcpStart);
                    }
                    rebuild();
                });
            rebuild();
        };
    }
    // DNS.
    std::uint32_t manual[3] = {};
    const int manualCount = manual_dns(manual);
    char dnsValue[96] = {};
    copy(dnsValue, sizeof(dnsValue), manualCount ? "Manual \xC2\xB7 " : "Automatic \xC2\xB7 ");
    const std::uint32_t* list = manualCount ? manual : net_.dns;
    const int listCount = manualCount ? manualCount : static_cast<int>(net_.dnsCount < 3 ? net_.dnsCount : 3);
    for (int i = 0; i < listCount; ++i) {
        if (i) append(dnsValue, sizeof(dnsValue), ", ");
        append_ip(dnsValue, sizeof(dnsValue), list[i]);
    }
    if (listCount == 0) append(dnsValue, sizeof(dnsValue), "none");
    Row* dns = row("globe", "DNS servers");
    dns->set_value(dnsValue);
    button(dns, editingDns_ ? "Cancel" : "Edit")->on_click = [this, manualCount] {
        editingDns_ = !editingDns_;
        manualDns_ = manualCount > 0;
        dnsText_[0] = '\0';
        std::uint32_t servers[3] = {};
        const int n = manual_dns(servers);
        for (int i = 0; i < n; ++i) {
            if (i) append(dnsText_, sizeof(dnsText_), ", ");
            append_ip(dnsText_, sizeof(dnsText_), servers[i]);
        }
        rebuild();
    };
    if (editingDns_) {
        Row* mode = row(nullptr, "Choose the name servers");
        mode->set_indent(true);
        ui::Select* how = select(mode, 220);
        how->add("Automatic (DHCP)").add("Manual");
        how->set_selected(manualDns_ ? 1 : 0);
        how->on_change = [this](int i) {
            manualDns_ = i == 1;
            rebuild();
        };
        if (manualDns_) {
            Row* servers = row(nullptr, "Name servers", "Up to three, separated by commas");
            servers->set_indent(true);
            ui::TextBox* box = at_right(servers, own(new ui::TextBox(servers)), 280, 36);
            box->set_text(dnsText_);
            box->set_placeholder("1.1.1.1, 8.8.8.8");
            box->on_change = [this](const char* text) { copy(dnsText_, sizeof(dnsText_), text); };
        }
        Row* actions = row(nullptr, saveError_[0] ? saveError_ : "");
        actions->set_indent(true);
        if (saveError_[0]) actions->set_unavailable(true);
        button(actions, "Save", ui::Button::Style::Primary)->on_click = [this] {
            saveError_[0] = '\0';
            if (!manualDns_) {
                std::unlink("/network.cfg");
                write_resolver(net_.dns, static_cast<int>(net_.dnsCount < 3 ? net_.dnsCount : 3));
                editingDns_ = false;
                rebuild();
                return;
            }
            std::uint32_t servers[3] = {};
            int count = 0;
            const char* p = dnsText_;
            while (*p) {
                while (*p == ' ' || *p == ',') ++p;
                char word[24] = {};
                int n = 0;
                while (*p && *p != ',' && *p != ' ' && n < 23) word[n++] = *p++;
                while (*p && *p != ',' && *p != ' ') ++p;
                if (!n) continue;
                if (count == 3 || !parse_ip(word, &servers[count])) {
                    copy(saveError_, sizeof(saveError_), count == 3 ? "At most three name servers"
                                                                    : "Each name server is four numbers from 0 to 255");
                    rebuild();
                    return;
                }
                ++count;
            }
            if (count == 0) {
                copy(saveError_, sizeof(saveError_), "Type at least one name server");
                rebuild();
                return;
            }
            char cfg[96] = "dns";
            for (int i = 0; i < count; ++i) {
                append(cfg, sizeof(cfg), " ");
                append_ip(cfg, sizeof(cfg), servers[i]);
            }
            append(cfg, sizeof(cfg), "\n");
            const bool kept = write_file("/network.cfg", cfg);
            write_resolver(servers, count);
            editingDns_ = false;
            if (!kept) copy(saveError_, sizeof(saveError_), "Set until you restart: the live image has no disk to keep it on");
            rebuild();
        };
    }
    end_card();
    if (!editingDns_ && saveError_[0]) note(saveError_, ui::theme().warning);

    heading("More settings");
    begin_card();
    Row* metered = row("activity", "Metered connection");
    unavailable(metered, "Coming in a future update");
    Row* off = row("power", up ? "Turn off this adapter" : "Turn on this adapter",
                   up ? "You'll lose your connection until you turn it back on" : "Asks DHCP for an address again");
    if (up) {
        button(off, "Turn off", ui::Button::Style::Danger)->on_click = [this] {
            ask("Turn off the Ethernet adapter?", "You'll lose your connection until you turn it back on.", "Turn off",
                "Cancel", [this](int choice) {
                    if (choice == 0) {
                        std::NetConfig c = net_;
                        net_set(&c, std::NetConfigDown);
                    }
                    rebuild();
                });
        };
    } else {
        button(off, "Turn on")->on_click = [this] {
            std::NetConfig c = net_;
            net_set(&c, std::NetConfigDhcpStart);
            rebuild();
        };
    }
    end_card();
}

void SettingsApp::build_network_advanced() {
    read_network();
    heading("Hardware and connection properties");
    begin_card();
    auto value_row = [this](const char* title, const char* value) { row(nullptr, title)->set_value(value); };
    char text[64] = {};
    if (linkOk_ && link_.driver[0]) {
        copy(text, sizeof(text), link_.driver);
        if (link_.version[0]) {
            append(text, sizeof(text), " ");
            append(text, sizeof(text), link_.version);
        }
    }
    value_row("Driver", text[0] ? text : netOk_ && net_.device[0] ? net_.device : "None");
    if (linkOk_ && link_.bus[0]) value_row("Bus address", link_.bus);
    if (linkOk_ && link_.firmware[0]) value_row("Firmware", link_.firmware);
    text[0] = '\0';
    if (linkOk_) link_speed_text(text, sizeof(text), link_);
    value_row("Link speed", text[0] ? text : netOk_ && net_.linkUp ? "Not reported by the driver" : "No link");
    text[0] = '\0';
    if (hasMac_) mac_text(text, sizeof(text), mac_);
    value_row("Physical address (MAC)", hasMac_ ? text : "None");
    value_row("Link", netOk_ && net_.linkUp ? "Up" : "Down");
    text[0] = '\0';
    if (net_.flags & std::NetConfigUp) {
        append_ip(text, sizeof(text), net_.address);
        append(text, sizeof(text), " / ");
        append_u64(text, sizeof(text), static_cast<std::uint64_t>(prefix_length(net_.netmask)));
    }
    value_row("IPv4 address", text[0] ? text : "None");
    text[0] = '\0';
    if (net_.gateway) append_ip(text, sizeof(text), net_.gateway);
    value_row("Gateway", text[0] ? text : "None");
    text[0] = '\0';
    for (std::uint32_t i = 0; i < net_.dnsCount && i < 3; ++i) {
        if (i) append(text, sizeof(text), ", ");
        append_ip(text, sizeof(text), net_.dns[i]);
    }
    value_row("DNS servers from DHCP", text[0] ? text : "None");
    text[0] = '\0';
    if (net_.dhcpServer) append_ip(text, sizeof(text), net_.dhcpServer);
    value_row("DHCP server", text[0] ? text : "None");
    value_row("Domain", net_.domain[0] ? net_.domain : "None");
    text[0] = '\0';
    if (net_.ntpServer) append_ip(text, sizeof(text), net_.ntpServer);
    value_row("Time server from DHCP", text[0] ? text : "None");
    end_card();

    heading("Data usage");
    std::SysStatsInfo stats = {};
    std::sys_stats(&stats);
    begin_card();
    char rx[48] = {}, tx[48] = {};
    append_bytes(rx, sizeof(rx), stats.netRxBytes);
    append_bytes(tx, sizeof(tx), stats.netTxBytes);
    row("download", "Received since the computer started")->set_value(rx);
    row("activity", "Sent since the computer started")->set_value(tx);
    end_card();

    heading("Reset");
    begin_card();
    Row* reset = row("reload", "Network reset", "Forgets name servers set by hand and asks DHCP for a new address");
    button(reset, "Reset now", ui::Button::Style::Danger)->on_click = [this] {
        ask("Reset the network?", "Name servers set by hand are forgotten and the address is asked for again.", "Reset",
            "Cancel", [this](int choice) {
                if (choice == 0) {
                    std::unlink("/network.cfg");
                    std::NetConfig c = net_;
                    net_set(&c, std::NetConfigDhcpStart);
                }
                rebuild();
            });
    };
    end_card();
}

// ---- Personalization ---------------------------------------------------------------------

void SettingsApp::build_background() {
    const ui::Theme& t = ui::theme();
    constexpr int kThumbW = 160, kThumbH = 90;
    if (thumbCount_ == 0) {
        // The theme's wallpaper first (drawn by the compositor), then the
        // pictures in /System/Assets/backgrounds.
        copy(thumbPaths_[thumbCount_++], sizeof(thumbPaths_[0]), "theme:");
        static std::DirEntry found[16];
        const std::uint64_t n = std::readdir(INSTANTOS_BACKGROUNDS_DIR, found, 16);
        for (std::uint64_t i = 0; n != fail && i < n && thumbCount_ < 12; ++i) {
            const char* name = found[i].name;
            const std::size_t len = std::strlen(name);
            if (len < 5 || find_ci(name + len - 4, ".png") != 0) continue;
            char path[160] = INSTANTOS_BACKGROUNDS_DIR "/";
            append(path, sizeof(path), name);
            if (thumbs_[thumbCount_].load(path) && thumbs_[thumbCount_].resize(kThumbW, kThumbH)) {
                copy(thumbPaths_[thumbCount_++], sizeof(thumbPaths_[0]), path);
            }
        }
    }
    char wallKey[96];
    user_key(wallKey, sizeof(wallKey), "desktop.wallpaper");
    if (!wallpaper_[0]) is_get(wallKey, wallpaper_, sizeof(wallpaper_));
    begin_card();
    Row* intro = row("image", "Choose a picture", "Click one to put it on the desktop at once");
    (void)intro;
    end_card();
    y_ -= 8;
    // The grid, in a card of its own under the row.
    Card* grid = own(new Card(content()));
    const int cols = (columnWidth_ - 32 + 16) / (kThumbW + 16);
    const int rows = (thumbCount_ + cols - 1) / (cols > 0 ? cols : 1);
    const int height = 20 + rows * (kThumbH + 24 + 16);
    grid->set_bounds({ columnX_, y_, columnWidth_, height });
    for (int i = 0; i < thumbCount_; ++i) {
        Thumb* thumb = own(new Thumb(grid));
        thumb->set_bounds({ 16 + (i % cols) * (kThumbW + 16), 16 + (i / cols) * (kThumbH + 24 + 16), kThumbW, kThumbH + 24 });
        thumb->set_image(i == 0 ? nullptr : &thumbs_[i]);
        const char* path = thumbPaths_[i];
        const char* name = i == 0 ? "Aster (theme)" : path;
        for (const char* q = path; *q; ++q) {
            if (i && *q == '/') name = q + 1;
        }
        thumb->set_label(name);
        const bool chosen = wallpaper_[0] ? std::strcmp(wallpaper_, path) == 0 : i == 0;
        thumb->set_selected(chosen);
        thumb->on_click = [this, path] {
            if (apply_background(path)) {
                copy(wallpaper_, sizeof(wallpaper_), path);
                saveError_[0] = '\0';
            } else {
                copy(saveError_, sizeof(saveError_), "The desktop didn't take the picture");
            }
            rebuild();
        };
    }
    y_ += height + 8;
    if (saveError_[0]) note(saveError_, t.danger);
    if (!is_persistent()) note("The live image keeps it until the restart.", t.textDim);
    begin_card();
    unavailable(row("image", "Choose a fit"), "Coming in a future update: pictures fill the screen");
    unavailable(row("palette", "Solid colour"), "Coming in a future update");
    end_card();
}

namespace {

// What ~/.config/theme.json chooses: the mode and the accent ("" none).
struct ThemeChoice {
    bool dark;
    char accent[16];
};

ThemeChoice read_theme_choice() {
    ThemeChoice choice = { ui::theme().dark, {} };
    char path[160];
    static char text[4096];
    const long n = read_file(theme_mode_path(path, sizeof(path)), text, sizeof(text));
    static ui::Json json;
    if (n > 0 && json.parse(text, static_cast<std::size_t>(n))) {
        if (const char* mode = json.string(json.member(json.root(), "mode"))) choice.dark = std::strcmp(mode, "dark") == 0;
        if (const char* accent = json.string(json.member(json.root(), "accent"))) {
            copy(choice.accent, sizeof(choice.accent), accent);
        }
    }
    return choice;
}

// Writes ~/.config/theme.json and the store's keys the desktop follows (it
// reads the file again and tells every window, this one too). False when
// the file could not be written.
bool save_theme_choice(const ThemeChoice& choice) {
    char dir[160];
    copy(dir, sizeof(dir), home_dir());
    std::mkdir(dir, 0700);   // an empty root has no /root yet
    append(dir, sizeof(dir), "/.config");
    std::mkdir(dir);
    char text[160] = "{ \"theme\": \"";
    append(text, sizeof(text), ui::theme().name());
    append(text, sizeof(text), choice.dark ? "\", \"mode\": \"dark\"" : "\", \"mode\": \"light\"");
    if (choice.accent[0]) {
        append(text, sizeof(text), ", \"accent\": \"");
        append(text, sizeof(text), choice.accent);
        append(text, sizeof(text), "\"");
    }
    append(text, sizeof(text), " }\n");
    char path[160];
    return write_file(theme_mode_path(path, sizeof(path)), text);
}

}  // namespace

namespace {
bool theme_is_dark() { return read_theme_choice().dark; }
void set_theme_dark(bool dark) {
    ThemeChoice choice = read_theme_choice();
    choice.dark = dark;
    if (save_theme_choice(choice)) {
        char key[96];
        user_setting_key(key, sizeof(key), "theme.mode");
        is_set(key, dark ? "dark" : "light");
    }
}

// Corners outside a rounded rect painted in `outside` (a picture drawn into
// a rounded frame).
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

// The wallpapers Appearance offers: the theme's own, then the pictures in
// /System/Assets/backgrounds, as 132 x 84 thumbnails.
struct Wallpapers {
    int count = 0;
    char paths[8][160] = {};
    ui::Image thumbs[8];
};
Wallpapers& wallpapers() {
    static Wallpapers w;
    if (w.count) return w;
    copy(w.paths[w.count++], sizeof(w.paths[0]), "theme:");
    static std::DirEntry found[24];
    const std::uint64_t n = std::readdir(INSTANTOS_BACKGROUNDS_DIR, found, 24);
    for (std::uint64_t i = 0; n != fail && i < n && w.count < 8; ++i) {
        const char* name = found[i].name;
        const std::size_t len = std::strlen(name);
        if (len < 5 || find_ci(name + len - 4, ".png") != 0) continue;
        char path[160] = INSTANTOS_BACKGROUNDS_DIR "/";
        append(path, sizeof(path), name);
        if (w.thumbs[w.count].load(path) && w.thumbs[w.count].resize(132, 84)) copy(w.paths[w.count++], sizeof(w.paths[0]), path);
    }
    return w;
}

// The theme's own wallpaper (as the desktop draws it) at a thumbnail's size.
void theme_wallpaper(ui::Image& image, int w, int h) {
    const ui::Theme& t = ui::theme();
    if (!image.create(w, h, t.color("wallpaper/base", t.canvas))) return;
    ui::Canvas c = image.canvas();
    ui::draw_mark_wallpaper(c);
    // As on the screen: opaque (the renderer leaves its own alpha).
    ui::Color* px = image.pixels();
    for (int i = 0; i < w * h; ++i) px[i].a = 255;
}

// Appearance's preview: the wallpaper in use with a window and the taskbar.
class ThemePreview : public ui::Control {
public:
    ThemePreview(ui::Control* parent, const char* wallpaper) : ui::Control(parent) {
        if (wallpaper[0] && std::strcmp(wallpaper, "theme:") != 0 && picture_.load(wallpaper)) picture_.resize(240, 150);
        if (!picture_.valid()) theme_wallpaper(picture_, 240, 150);
    }

protected:
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const Rect all = { 0, 0, 240, 150 };
        if (picture_.valid()) c.image(picture_, ui::Point { 0, 0 });
        else c.fill(all, t.color("wallpaper/base", t.canvas));
        const Rect w = { 14, 15, 139, 84 };
        c.fill_rounded(w, 4, t.window);
        c.frame(w, t.border, 1, 4);
        c.fill({ w.x + 1, w.y + 1, w.width - 2, 11 }, t.color("bg/chrome", t.canvas));
        c.fill_rounded({ w.x + 8, w.y + 27, 83, 4 }, 2, t.textDisabled);
        c.fill_rounded({ w.x + 8, w.y + 60, 31, 12 }, 2, t.accent);
        c.fill({ 0, 133, 240, 17 }, t.color("bg/chrome", t.canvas));
        c.fill({ 0, 133, 240, 1 }, t.border);
        round_corners(c, all, 8, t.window);
    }

private:
    ui::Image picture_;
};

// Figma's segmented control: a raised track, the chosen item white (r6).
class Segmented : public ui::Control {
public:
    explicit Segmented(ui::Control* parent) : ui::Control(parent) {}
    Segmented& add(const char* text, bool enabled = true) {
        if (count_ < 4) {
            items_[count_] = text;
            enabled_[count_++] = enabled;
        }
        return *this;
    }
    Segmented& set_selected(int i) { selected_ = i; invalidate(); return *this; }
    int width_needed() const {
        int w = 4;
        for (int i = 0; i < count_; ++i) w += item_width(i);
        return w;
    }
    ui::Callback<void(int)> on_choose;

protected:
    int item_width(int i) const { return ui::theme().font().width(items_[i]) + 26; }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        c.fill_rounded({ 0, 0, bounds().width, bounds().height }, 8, t.subtle);
        int x = 2;
        for (int i = 0; i < count_; ++i) {
            const int w = item_width(i);
            const Rect r = { x, 2, w, bounds().height - 4 };
            if (i == selected_) c.fill_rounded(r, 6, t.window);
            else if (i == hover_ && enabled_[i]) c.fill_rounded(r, 6, t.controlHover);
            c.text(r, items_[i], i == selected_ ? t.fontMedium() : t.font(), enabled_[i] ? t.text : t.textDisabled,
                   ui::AlignCenter | ui::AlignMiddle);
            x += w;
        }
    }
    int at(int px) const {
        int x = 2;
        for (int i = 0; i < count_; ++i) {
            const int w = item_width(i);
            if (px >= x && px < x + w) return i;
            x += w;
        }
        return -1;
    }
    void mouse_move(const ui::MouseEvent& m) override {
        const int h = at(m.x);
        if (h != hover_) {
            hover_ = h;
            invalidate();
        }
    }
    void mouse_leave() override {
        hover_ = -1;
        invalidate();
    }
    void mouse_up(const ui::MouseEvent& m) override {
        const int i = at(m.x);
        if (m.button == ui::MouseLeft && i >= 0 && enabled_[i] && i != selected_) {
            selected_ = i;
            invalidate();
            if (on_choose) on_choose(i);
        }
    }

private:
    const char* items_[4] = {};
    bool enabled_[4] = {};
    int count_ = 0;
    int selected_ = 0;
    int hover_ = -1;
};

// The wallpapers in a row: 132 x 84, the one in use with an accent ring.
class WallpaperStrip : public ui::Control {
public:
    WallpaperStrip(ui::Control* parent, const char* current) : ui::Control(parent) {
        copy(current_, sizeof(current_), current);
        theme_wallpaper(theme_, 132, 84);
    }
    ui::Callback<void(const char*)> on_choose;

protected:
    int shown() const {
        const int fit = (bounds().width + 12) / 144;
        return fit < wallpapers().count ? fit : wallpapers().count;
    }
    Rect thumb(int i) const { return { i * 144, 0, 132, 84 }; }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        Wallpapers& w = wallpapers();
        for (int i = 0; i < shown(); ++i) {
            const Rect r = thumb(i);
            if (i == 0 && theme_.valid()) c.image(theme_, ui::Point { r.x, r.y });
            else if (i == 0) c.fill(r, t.color("wallpaper/base", t.canvas));
            else c.image(w.thumbs[i], ui::Point { r.x, r.y });
            round_corners(c, r, 8, t.window);
            const bool on = current_[0] ? std::strcmp(current_, w.paths[i]) == 0 : i == 0;
            if (on) c.frame(r, t.accent, 2, 8);
            else c.frame(r, i == hover_ ? t.borderControl : t.border, 1, 8);
        }
    }
    void mouse_move(const ui::MouseEvent& m) override {
        int h = -1;
        for (int i = 0; i < shown(); ++i) {
            if (thumb(i).contains(m.x, m.y)) h = i;
        }
        if (h != hover_) {
            hover_ = h;
            invalidate();
        }
    }
    void mouse_up(const ui::MouseEvent& m) override {
        for (int i = 0; i < shown(); ++i) {
            if (m.button == ui::MouseLeft && thumb(i).contains(m.x, m.y) && on_choose) on_choose(wallpapers().paths[i]);
        }
    }

private:
    char current_[160] = {};
    int hover_ = -1;
    ui::Image theme_;
};
}  // namespace

// Appearance (Figma Settings 06): the theme with a preview, the wallpaper,
// text.
void SettingsApp::build_appearance() {
    const ui::Theme& t = ui::theme();
    char wallKey[96];
    user_key(wallKey, sizeof(wallKey), "desktop.wallpaper");
    if (!wallpaper_[0]) is_get(wallKey, wallpaper_, sizeof(wallpaper_));

    Card* current = own(new Card(content()));
    current->set_bounds({ columnX_, y_, columnWidth_, 184 });
    ThemePreview* preview = own(new ThemePreview(current, wallpaper_));
    preview->set_bounds({ 17, 17, 240, 150 });
    ui::Label* themeLabel = own(new ui::Label(current, "Theme"));
    themeLabel->set_font(&t.fontSmallMedium());
    themeLabel->set_color(t.textDim);
    themeLabel->set_bounds({ 277, 17, 200, 16 });
    Segmented* mode = own(new Segmented(current));
    mode->add("Light").add("Dark").add("Match sunset", false);
    mode->set_selected(read_theme_choice().dark ? 1 : 0);
    mode->set_bounds({ 277, 41, mode->width_needed(), 32 });
    mode->on_choose = [this](int i) {
        set_theme_dark(i == 1);
        rebuild();
    };
    ui::Label* modeNote = own(new ui::Label(current, "Apps and the desktop change at once. Match sunset comes later."));
    modeNote->set_font(&t.fontSmall());
    modeNote->set_color(t.textDim);
    modeNote->set_bounds({ 277, 81, columnWidth_ - 277 - 17, 16 });
    y_ += 184 + 6;

    heading_link("Wallpaper", "Browse\xE2\x80\xA6")->on_click = [this] { navigate("background"); };
    begin_card();
    Row* strip = row(nullptr, "", nullptr, 116);
    WallpaperStrip* thumbs = own(new WallpaperStrip(strip, wallpaper_));
    thumbs->set_bounds({ 16, 16, columnWidth_ - 32, 84 });
    thumbs->on_choose = [this](const char* path) {
        char chosen[160] = {};
        copy(chosen, sizeof(chosen), path);
        if (apply_background(chosen)) {
            copy(wallpaper_, sizeof(wallpaper_), chosen);
            saveError_[0] = '\0';
        } else {
            copy(saveError_, sizeof(saveError_), "The desktop didn't take the picture");
        }
        rebuild();
    };
    Row* fit = row("image", "Fit");
    select(fit, 180)->add("Fill screen").set_selected(0);
    Row* daily = row("clock", "Change every day", "Coming in a future update");
    daily->set_unavailable(true);
    toggle(daily, false)->set_enabled(false);
    end_card();
    if (saveError_[0]) note(saveError_, t.danger);

    heading("Text");
    begin_card();
    Row* size = row("type", "Text size", "The UI draws at one scale for now");
    size->set_unavailable(true);
    ui::Label* pct = own(new ui::Label(size, "100%"));
    pct->set_font(&mono12());
    pct->set_color(t.textDisabled);
    pct->set_align(ui::AlignRight | ui::AlignMiddle);
    place_right(size, pct, 34, 16);
    ui::Slider* slider = own(new ui::Slider(size));
    slider->set_range(80, 150).set_value(100);
    slider->set_enabled(false);
    place_right(size, slider, 200, 20);
    Row* font = row("type", "Font");
    select(font, 180)->add("Inter").set_selected(0);
    end_card();

    heading("More");
    begin_card();
    link(row("palette", "Accent colour", "Buttons, selection, focus"), "colors");
    link(row("layout-grid", "Start", "Pinned apps, recent files"), "start");
    end_card();
}

void SettingsApp::build_colors() {
    const ui::Theme& t = ui::theme();
    // What the file says now (the running apps may be a moment behind).
    const ThemeChoice choice = read_theme_choice();
    begin_card();
    Row* mode = row("moon", "Choose your mode", "Light or dark, for apps and the desktop");
    ui::Select* s = select(mode, 200);
    s->add("Light").add("Dark");
    s->set_selected(choice.dark ? 1 : 0);
    s->on_change = [this](int i) {
        ThemeChoice next = read_theme_choice();
        next.dark = i == 1;
        if (!save_theme_choice(next)) {
            copy(saveError_, sizeof(saveError_), "Couldn't write ~/.config/theme.json");
        } else {
            saveError_[0] = '\0';
            char key[96];
            user_key(key, sizeof(key), "theme.mode");
            is_set(key, next.dark ? "dark" : "light");
        }
        rebuild();
    };
    unavailable(row("layers", "Transparency effects"), "Coming in a future update: the taskbar always blurs");
    end_card();
    if (saveError_[0]) note(saveError_, t.danger);

    heading("Accent colour");
    begin_card();
    Row* accent = row("palette", "Accent colour", "Buttons, selection, focus and the start button");
    const int count = t.accent_count();
    int chosen = 0;
    for (int i = 0; i < count; ++i) {
        if (std::strcmp(t.accent_at(i)->id, choice.accent[0] ? choice.accent : t.accent_id()) == 0) chosen = i;
    }
    if (count > 0) accent->set_value(t.accent_at(chosen)->name);
    Swatches* swatches = at_right(accent, own(new Swatches(accent)), Swatches::width_for(count), 44);
    for (int i = 0; i < count; ++i) swatches->add(t.accent_at(i)->swatch);
    swatches->set_selected(chosen);
    swatches->on_choose = [this](int i) {
        const ui::ThemeAccent* picked = ui::theme().accent_at(i);
        if (!picked) return;
        ThemeChoice next = read_theme_choice();
        copy(next.accent, sizeof(next.accent), picked->id);
        if (!save_theme_choice(next)) {
            copy(saveError_, sizeof(saveError_), "Couldn't write ~/.config/theme.json");
        } else {
            saveError_[0] = '\0';
            char key[96];
            user_key(key, sizeof(key), "theme.accent");
            is_set(key, picked->id);
        }
        rebuild();
    };
    end_card();
}

void SettingsApp::build_visual_effects() {
    const ui::Theme& t = ui::theme();
    begin_card();
    Row* motion = row("sparkles", "Animation effects", "Windows and menus fade and slide as they open and close");
    ui::Switch* on = at_right(motion, own(new ui::Switch(motion, "")), 48, 32);
    char key[96];
    user_key(key, sizeof(key), "desktop.animations");
    on->set_on(is_get_int(key, 1) != 0);
    on->on_change = [this](bool value) {
        char k[96];
        user_key(k, sizeof(k), "desktop.animations");
        is_set_int(k, value ? 1 : 0);
        rebuild();
    };
    unavailable(row("layers", "Transparency effects"), "Coming in a future update: the taskbar always blurs");
    end_card();
    (void)t;
}

void SettingsApp::build_start() {
    const ui::Theme& t = ui::theme();
    begin_card();
    Row* recent = row("clock", "Show recently opened files", "Files you opened in Notepad or from the start menu");
    ui::Switch* on = at_right(recent, own(new ui::Switch(recent, "")), 48, 32);
    char showKey[96];
    user_key(showKey, sizeof(showKey), "start.show-recent");
    on->set_on(is_get_int(showKey, 1) != 0);
    on->on_change = [this](bool value) {
        char key[96];
        user_key(key, sizeof(key), "start.show-recent");
        is_set_int(key, value ? 1 : 0);
        rebuild();
    };
    int count = 0;
    char key[96];
    for (int i = 0; i < 20; ++i) {
        user_key(key, sizeof(key), "recent.files.");
        append_u64(key, sizeof(key), static_cast<std::uint64_t>(i));
        if (is_get(key, nullptr, 0) >= 0) ++count;
    }
    Row* clear = row("clock", "Clear recent files", "The start menu forgets them; the files stay");
    char countText[32] = {};
    append_u64(countText, sizeof(countText), static_cast<std::uint64_t>(count));
    append(countText, sizeof(countText), count == 1 ? " file" : " files");
    clear->set_value(countText);
    ui::Button* b = button(clear, "Clear");
    b->set_enabled(count > 0);
    b->on_click = [this] {
        char key[96];
        user_key(key, sizeof(key), "recent.files.");
        is_delete_prefix(key);
        rebuild();
    };
    end_card();

    heading("Pinned apps");
    char pins[IS_VALUE_MAX] = {};
    char pinsKey[96];
    user_key(pinsKey, sizeof(pinsKey), "start.pins");
    const bool custom = is_get(pinsKey, pins, sizeof(pins)) >= 0;
    if (!custom) copy(pins, sizeof(pins), "Terminal,Files,Ladybird,NetSurf,Notepad,Settings,Wallpapers,Cube");
    begin_card();
    int shown = 0;
    const char* p = pins;
    static char names[16][64];
    while (*p && shown < 16) {
        int n = 0;
        while (*p && *p != ',' && n < 63) names[shown][n++] = *p++;
        names[shown][n] = '\0';
        while (*p && *p != ',') ++p;
        if (*p == ',') ++p;
        if (!n) continue;
        ui::AppManifest manifest;
        if (!ui::find_app(names[shown], manifest)) continue;   // (a default that is not installed)
        Row* r = row(manifest.icon[0] ? manifest.icon : "app", names[shown]);
        const int index = shown;
        button(r, "Unpin")->on_click = [this, index] {
            // start.pins without this one (the list as shown).
            char list[IS_VALUE_MAX] = {};
            int k = 0;
            for (int i = 0; i < 16 && names[i][0]; ++i) {
                if (i == index) continue;
                ui::AppManifest m;
                if (!ui::find_app(names[i], m)) continue;
                if (k++) append(list, sizeof(list), ",");
                append(list, sizeof(list), names[i]);
            }
            char key[96];
            user_key(key, sizeof(key), "start.pins");
            is_set(key, list);
            rebuild();
        };
        ++shown;
    }
    if (shown < 16) names[shown][0] = '\0';
    if (shown == 0) unavailable(row("layout-grid", "Nothing is pinned"), "Right-click an app in the start menu to pin it");
    Row* reset = row(nullptr, "Right-click an app in the start menu to pin it or move it to the front");
    reset->set_indent(false);
    ui::Button* r = button(reset, "Reset to the defaults");
    r->set_enabled(custom);
    r->on_click = [this] {
        char key[96];
        user_key(key, sizeof(key), "start.pins");
        is_delete(key);
        rebuild();
    };
    end_card();
    if (!is_persistent()) note("The live image keeps these until the restart.", t.textDim);
}

// ---- Apps ------------------------------------------------------------------------------------

namespace {
// Bytes in a folder and everything under it (at most 6 levels).
std::uint64_t folder_bytes(const char* dir, int depth = 0) {
    if (depth > 6) return 0;
    static std::DirEntry found[7][64];
    const std::uint64_t n = std::readdir(dir, found[depth], 64);
    std::uint64_t total = 0;
    for (std::uint64_t i = 0; n != fail && i < n && i < 64; ++i) {
        const std::DirEntry& e = found[depth][i];
        if (e.name[0] == '.' && (!e.name[1] || (e.name[1] == '.' && !e.name[2]))) continue;
        char path[512];
        copy(path, sizeof(path), dir);
        append(path, sizeof(path), "/");
        append(path, sizeof(path), e.name);
        if (e.type == std::FileType::Directory) {
            total += folder_bytes(path, depth + 1);
        } else {
            std::Stat st = {};
            if (std::stat(path, &st) != fail) total += st.st_size;
        }
    }
    return total;
}

// Removes a folder and everything in it.
bool remove_tree(const char* dir, int depth = 0) {
    if (depth > 8) return false;
    std::DirEntry found[32];
    for (;;) {
        const std::uint64_t n = std::readdir(dir, found, 32);
        if (n == fail) return false;
        int removed = 0;
        for (std::uint64_t i = 0; i < n && i < 32; ++i) {
            const std::DirEntry& e = found[i];
            if (e.name[0] == '.' && (!e.name[1] || (e.name[1] == '.' && !e.name[2]))) continue;
            char path[512];
            copy(path, sizeof(path), dir);
            append(path, sizeof(path), "/");
            append(path, sizeof(path), e.name);
            if (e.type == std::FileType::Directory) {
                if (!remove_tree(path, depth + 1)) return false;
            } else if (std::unlink(path) == fail) {
                return false;
            }
            ++removed;
        }
        if (removed == 0) break;
    }
    return std::rmdir(dir) != fail;
}

struct InstalledApp {
    ui::AppManifest manifest;
    std::uint64_t bytes;
    bool user;          // in ~/Apps (yours to remove)
    ui::Image icon;
};
InstalledApp gApps[32];
int gAppCount = 0;

// An installed app: its icon in a 32 px tile, the name, where it came from,
// its size, a ⋮ button (the page opens the menu).
class AppRow : public ui::Control {
public:
    AppRow(ui::Control* parent, int index, bool divider) : ui::Control(parent), index_(index), divider_(divider) {}
    ui::Callback<void(ui::Point)> on_more;
    ui::Callback<void()> on_open;

protected:
    Rect more() const { return { bounds().width - 16 - 32, (bounds().height - 32) / 2, 32, 32 }; }
    void paint(ui::Canvas& c) override {
        const ui::Theme& t = ui::theme();
        const InstalledApp& a = gApps[index_];
        const int h = bounds().height;
        if (divider_) c.fill({ 0, 0, bounds().width, 1 }, t.divider);
        if (hovered()) c.fill_rounded({ 4, 4, bounds().width - 8, h - 8 }, t.rowRadius, t.subtle);
        c.fill_rounded({ 16, (h - 32) / 2, 32, 32 }, 8, t.subtle);
        if (a.icon.valid()) c.image(a.icon, ui::Point { 24, (h - 16) / 2 });
        c.text({ 60, h / 2 - 19, bounds().width - 300, 20 }, a.manifest.name, t.font(), t.text);
        char desc[96] = {};
        copy(desc, sizeof(desc), a.user ? "Installed by you" : "Built-in");
        if (a.manifest.description[0]) {
            append(desc, sizeof(desc), " \xC2\xB7 ");
            append(desc, sizeof(desc), a.manifest.description);
        }
        c.text({ 60, h / 2 + 3, bounds().width - 300, 16 }, desc, t.fontSmall(), t.textDim);
        char size[24] = {};
        append_bytes(size, sizeof(size), a.bytes);
        c.text({ bounds().width - 60 - 120, 0, 120, h }, size, mono12(), t.color("text/strong", t.text),
               ui::AlignRight | ui::AlignMiddle);
        const Rect m = more();
        if (overMore_) c.fill_rounded(m, 8, t.controlHover);
        if (const ui::Image* i = icon("more-v", t.color("text/strong", t.text), 16)) c.image(*i, ui::Point { m.x + 8, m.y + 8 });
    }
    void mouse_move(const ui::MouseEvent& m) override {
        const bool over = more().contains(m.x, m.y);
        if (over != overMore_) {
            overMore_ = over;
            invalidate();
        }
    }
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override {
        overMore_ = false;
        invalidate();
    }
    void mouse_up(const ui::MouseEvent& m) override {
        if (m.button != ui::MouseLeft) return;
        if (more().contains(m.x, m.y)) {
            if (on_more) on_more(ui::Point { more().right(), more().bottom() + 4 });
        } else if (on_open) {
            on_open();
        }
    }

private:
    int index_;
    bool divider_;
    bool overMore_ = false;
};

// The grid's tile: the icon large, the name, the size.
class AppTile : public Card {
public:
    AppTile(ui::Control* parent, int index) : Card(parent), index_(index) {}
    ui::Callback<void()> on_open;

protected:
    void paint(ui::Canvas& c) override {
        Card::paint(c);
        const ui::Theme& t = ui::theme();
        const InstalledApp& a = gApps[index_];
        if (hovered()) c.frame({ 0, 0, bounds().width, bounds().height }, t.borderControl, 1, t.cardRadius);
        c.fill_rounded({ 17, 17, 40, 40 }, 10, t.subtle);
        if (a.icon.valid()) c.image(a.icon, ui::Point { 29, 29 });
        c.text({ 17, 69, bounds().width - 34, 20 }, a.manifest.name, semi13(), t.text);
        char size[24] = {};
        append_bytes(size, sizeof(size), a.bytes);
        c.text({ 17, 91, bounds().width - 34, 16 }, size, mono12(), t.textDim);
    }
    void mouse_enter() override { invalidate(); }
    void mouse_leave() override { invalidate(); }
    void mouse_up(const ui::MouseEvent& m) override {
        if (m.button == ui::MouseLeft && on_open) on_open();
    }

private:
    int index_;
};
}  // namespace

// Apps › Installed apps (Figma Settings 11): find, sort, list or grid; each
// app's ⋮ menu opens it, finds it in Store or uninstalls one of yours.
void SettingsApp::build_apps() {
    const ui::Theme& t = ui::theme();
    if (gAppCount == 0) {
        char userApps[160];
        copy(userApps, sizeof(userApps), home_dir());
        append(userApps, sizeof(userApps), "/Apps");
        const char* roots[] = { INSTANTOS_APPS_DIR, userApps };
        for (int r = 0; r < 2; ++r) {
            static std::DirEntry found[32];
            const std::uint64_t n = std::readdir(roots[r], found, 32);
            for (std::uint64_t i = 0; n != fail && i < n && gAppCount < 32; ++i) {
                if (found[i].name[0] == '.') continue;
                char dir[256];
                copy(dir, sizeof(dir), roots[r]);
                append(dir, sizeof(dir), "/");
                append(dir, sizeof(dir), found[i].name);
                InstalledApp& a = gApps[gAppCount];
                if (!a.manifest.load(dir)) continue;
                a.user = r == 1;
                a.bytes = folder_bytes(dir);
                a.icon.reset();
                // The icons are white line drawings: each app's colour (as the
                // design gives them), else the strong ink.
                if (a.manifest.icon[0] && a.icon.load_svg(a.manifest.icon, 16, 16)) {
                    static const struct { const char* name; std::uint32_t color; } kTints[] = {
                        { "NetSurf", 0x13848a }, { "Browser", 0x13848a }, { "Music", 0xc0473d }, { "Photos", 0xb0621c },
                        { "Notepad", 0x8a7612 }, { "Notes", 0x8a7612 }, { "Store", 0x6a55c9 }, { "Terminal", 0x2f8a52 },
                        { "Files", 0x2559e0 }, { "Task Manager", 0x2f8a52 }, { "Install Zandex", 0x2559e0 },
                    };
                    ui::Color tint = t.color("text/strong", t.text);
                    for (const auto& k : kTints) {
                        if (std::strcmp(k.name, a.manifest.name) == 0) tint = ui::rgb(k.color);
                    }
                    a.icon.tint(tint);
                }
                ++gAppCount;
            }
        }
    }
    // The tools: search, sort, list or grid.
    ui::TextBox* search = own(new ui::TextBox(content()));
    char placeholder[48] = "Search ";
    append_u64(placeholder, sizeof(placeholder), static_cast<std::uint64_t>(gAppCount));
    append(placeholder, sizeof(placeholder), " apps");
    static char placeholderText[48];
    copy(placeholderText, sizeof(placeholderText), placeholder);
    search->set_placeholder(placeholderText);
    search->set_icon(icon("search", t.textDim, 16));
    search->set_bounds({ columnX_, y_, 320, 32 });
    search->set_text(appFilter_);
    search->on_change = [this](const char* text) {
        copy(appFilter_, sizeof(appFilter_), text);
        rebuild();
        if (appSearch_) appSearch_->focus();
    };
    appSearch_ = search;
    Segmented* view = own(new Segmented(content()));
    view->add("List").add("Grid").set_selected(appGrid_ ? 1 : 0);
    const int vw = view->width_needed();
    view->set_bounds({ columnX_ + columnWidth_ - vw, y_, vw, 32 });
    view->on_choose = [this](int i) {
        appGrid_ = i == 1;
        rebuild();
    };
    ui::Select* sort = own(new ui::Select(content()));
    sort->add("Sort by name").add("Sort by size").set_selected(appSort_);
    sort->set_bounds({ columnX_ + columnWidth_ - vw - 8 - 170, y_, 170, 32 });
    sort->on_change = [this](int i) {
        appSort_ = i;
        rebuild();
    };
    y_ += 32 + 20;

    // Which apps, in which order.
    int order[32];
    int shown = 0;
    for (int i = 0; i < gAppCount; ++i) {
        if (appFilter_[0] && find_ci(gApps[i].manifest.name, appFilter_) < 0 &&
            find_ci(gApps[i].manifest.description, appFilter_) < 0) continue;
        order[shown++] = i;
    }
    for (int i = 1; i < shown; ++i) {
        const int v = order[i];
        int j = i;
        while (j > 0) {
            const InstalledApp& a = gApps[order[j - 1]];
            const InstalledApp& b = gApps[v];
            bool before;
            if (appSort_ == 1) {
                before = a.bytes >= b.bytes;
            } else {
                const char* x = a.manifest.name;
                const char* y = b.manifest.name;
                int k = 0;
                while (x[k] && lower(x[k]) == lower(y[k])) ++k;
                before = lower(x[k]) <= lower(y[k]);
            }
            if (before) break;
            order[j] = order[j - 1];
            --j;
        }
        order[j] = v;
    }
    if (!appMenu_) appMenu_ = new ui::Menu(this);
    auto open_menu = [this](int index, ui::Point at) {
        const InstalledApp& a = gApps[index];
        appMenu_->clear();
        appMenu_->add("Open", icon("external-link", ui::theme().text, 16));
        appMenu_->add("App settings", icon("settings", ui::theme().textDisabled, 16), false, false);
        appMenu_->add("Find in Store", icon("refresh", ui::theme().text, 16));
        appMenu_->add("Reset app data", icon("rotate-ccw", ui::theme().textDisabled, 16), false, false);
        appMenu_->add_separator();
        appMenu_->add("Uninstall", icon("trash", a.user ? ui::theme().danger : ui::theme().textDisabled, 16), true, a.user);
        appMenu_->on_choose = [this, index](int choice) {
            InstalledApp& app = gApps[index];
            if (choice == 0) {
                spawn(app.manifest.launch);
            } else if (choice == 2) {
                ui::AppManifest store = {};
                if (ui::find_app("Store", store)) spawn(store.launch);
            } else if (choice == 5) {
                char question[96] = "Uninstall ";
                append(question, sizeof(question), app.manifest.name);
                append(question, sizeof(question), "?");
                ask(question, "It goes from ~/Apps with everything in its folder.", "Uninstall", "Cancel", [this, index](int c) {
                    if (c == 0) {
                        if (!remove_tree(gApps[index].manifest.dir)) {
                            copy(saveError_, sizeof(saveError_), "Couldn't remove the app's folder");
                        }
                        gAppCount = 0;   // list them again
                    }
                    rebuild();
                });
            }
        };
        appMenu_->open_at(at, true);
    };
    if (appGrid_) {
        const int cols = 4;
        const int w = (columnWidth_ - 12 * (cols - 1)) / cols;
        for (int i = 0; i < shown; ++i) {
            AppTile* tile = own(new AppTile(content(), order[i]));
            tile->set_bounds({ columnX_ + (i % cols) * (w + 12), y_ + (i / cols) * (124 + 12), w, 124 });
            const char* launch = gApps[order[i]].manifest.launch;
            tile->on_open = [launch] { spawn(launch); };
        }
        y_ += ((shown + cols - 1) / cols) * (124 + 12);
    } else {
        Card* list = own(new Card(content()));
        int h = 0;
        for (int i = 0; i < shown; ++i) {
            AppRow* r = own(new AppRow(list, order[i], i > 0));
            r->set_bounds({ 1, 1 + h, columnWidth_ - 2, i == 0 ? 58 : 59 });
            const int index = order[i];
            r->on_more = [this, r, index, open_menu](ui::Point at) {
                ui::Point p = at;
                for (ui::Control* c = r; c; c = c->parent()) {
                    p.x += c->bounds().x;
                    p.y += c->bounds().y;
                }
                open_menu(index, p);
            };
            const char* launch = gApps[index].manifest.launch;
            r->on_open = [launch] { spawn(launch); };
            h += i == 0 ? 58 : 59;
        }
        list->set_bounds({ columnX_, y_, columnWidth_, h + 2 });
        y_ += h + 2 + 8;
    }
    if (shown == 0) note(appFilter_[0] ? "No app matches." : "There are no bundles in /Apps", t.textDim);
    if (saveError_[0]) note(saveError_, t.danger);
}

void SettingsApp::user_key(char* out, std::size_t size, const char* key) {
    ac_account me = {};
    out[0] = '\0';
    if (ac_me(&me) == 0 && me.uid != 0) {
        append(out, size, "user.");
        append(out, size, me.name);
        append(out, size, ".");
    }
    append(out, size, key);
}

// ---- Time & language ---------------------------------------------------------------------------

void SettingsApp::start_sync() {
    std::Stat st = {};
    if (std::stat("/bin/sntp", &st) == fail) {
        copy(syncStatus_, sizeof(syncStatus_), "There's no time client (/bin/sntp) on this system");
        return;
    }
    static char server[64];
    server[0] = '\0';
    is_get("time.server", server, sizeof(server));
    const char* const argv[] = { "/bin/sntp", "-s", server[0] ? server : nullptr, nullptr };
    const std::uint64_t pid = std::spawn("/bin/sntp", argv);
    if (pid == fail) {
        copy(syncStatus_, sizeof(syncStatus_), "Couldn't start /bin/sntp");
        return;
    }
    syncPid_ = pid;
    syncStarted_ = std::gettime();
    copy(syncStatus_, sizeof(syncStatus_), "Asking the time server\xE2\x80\xA6");
}

void SettingsApp::check_sync() {
    int status = 0;
    const std::uint64_t done = std::wait(syncPid_, &status, 1 /* WNOHANG */);
    if (done == syncPid_) {
        syncPid_ = 0;
        const bool ok = (status & 0x7F) == 0 && ((status >> 8) & 0xFF) == 0;
        if (ok) {
            is_set_int("time.last-sync", static_cast<long>(unix_ns() / 1000000000ull));
            copy(syncStatus_, sizeof(syncStatus_), "Synced just now");
        } else {
            copy(syncStatus_, sizeof(syncStatus_), "Couldn't reach the time server");
        }
        rebuild();
    } else if (std::gettime() - syncStarted_ > 20000) {
        zdex_process_end(static_cast<std::uint32_t>(syncPid_));
        std::wait(syncPid_, &status, 0);
        syncPid_ = 0;
        copy(syncStatus_, sizeof(syncStatus_), "The time server didn't answer");
        rebuild();
    }
}

namespace {
// Date & time's clock (Figma Settings 08): the time in JetBrains Mono Medium
// 40 (-2 tracking), the date and the zone under it, how the clock was set.
class ClockCard : public Card {
public:
    explicit ClockCard(ui::Control* parent, const SettingsApp* app) : Card(parent), app_(app) {}

protected:
    void paint(ui::Canvas& c) override {
        Card::paint(c);
        const ui::Theme& t = ui::theme();
        const std::int64_t utc = static_cast<std::int64_t>(unix_ns() / 1000000000ull);
        const std::int64_t local = std::tz::local(utc);
        char time[24] = {};
        std::tz::clock_text(time, sizeof(time), local, true);
        c.text({ 21, 21, bounds().width - 220, 48 }, time, mono_clock(), t.text, ui::AlignLeft | ui::AlignMiddle, -2.0f);
        char line[128] = {};
        date_text(line, sizeof(line), civil(static_cast<std::uint64_t>(local) * 1000000000ull));
        const std::tz::Zone& z = *std::tz::prefs().zone;
        append(line, sizeof(line), " \xC2\xB7 ");
        append(line, sizeof(line), z.name);
        if (std::strcmp(z.name, "UTC") != 0) {
            char off[16] = {};
            std::tz::offset_text(off, sizeof(off), z, utc);
            append(line, sizeof(line), " (");
            append(line, sizeof(line), off);
            append(line, sizeof(line), ")");
        }
        c.text({ 21, 73, bounds().width - 220, 16 }, line, t.fontSmall(), t.color("text/strong", t.text));
        // How the clock was set: synced (when), syncing, or not.
        char chip[48] = {};
        const char* chipIcon = "circle-check";
        Color fill = t.successSoft, ink = t.success;
        const long last = is_get_int("time.last-sync", 0);
        if (app_->syncPid_) {
            copy(chip, sizeof(chip), "Syncing\xE2\x80\xA6");
            chipIcon = "refresh";
            fill = t.infoSoft;
            ink = t.info;
        } else if (last > 0) {
            const std::int64_t ago = (utc - last) / 60;
            copy(chip, sizeof(chip), "Synced ");
            if (ago < 1) {
                append(chip, sizeof(chip), "just now");
            } else if (ago < 60) {
                append_u64(chip, sizeof(chip), static_cast<std::uint64_t>(ago));
                append(chip, sizeof(chip), " min ago");
            } else if (ago < 48 * 60) {
                append_u64(chip, sizeof(chip), static_cast<std::uint64_t>(ago / 60));
                append(chip, sizeof(chip), ago / 60 == 1 ? " hour ago" : " hours ago");
            } else {
                append_u64(chip, sizeof(chip), static_cast<std::uint64_t>(ago / 1440));
                append(chip, sizeof(chip), " days ago");
            }
        } else {
            copy(chip, sizeof(chip), "Not synced");
            chipIcon = "minus-circle";
            fill = t.subtle;
            ink = t.textDim;
        }
        draw_chip(c, bounds().width - 21 - chip_width(chipIcon, chip), 44, chipIcon, chip, fill, ink);
    }

private:
    const SettingsApp* app_;
};

const char* const kTimeServers[] = { "", "pool.ntp.org", "time.cloudflare.com", "time.google.com" };
}  // namespace

// Time & language › Date & time (Figma Settings 08).
void SettingsApp::build_datetime() {
    read_network();
    ClockCard* card = own(new ClockCard(content(), this));
    card->set_bounds({ columnX_, y_, columnWidth_, 110 });
    clock_ = card;
    y_ += 110 + 20;

    begin_card();
    const bool automatic = is_get_int("time.auto-sync", 1) != 0;
    char server[64] = {};
    is_get("time.server", server, sizeof(server));
    char desc[128] = "Uses ";
    if (server[0]) {
        append(desc, sizeof(desc), server);
    } else if (net_.ntpServer) {
        append_ip(desc, sizeof(desc), net_.ntpServer);
        append(desc, sizeof(desc), " (from your network)");
    } else {
        append(desc, sizeof(desc), "pool.ntp.org");
    }
    append(desc, sizeof(desc), " when the network comes up");
    Row* autoRow = row("refresh", "Set time automatically", syncStatus_[0] && !automatic ? syncStatus_ : desc);
    toggle(autoRow, automatic)->on_change = [this](bool on) {
        is_set_int("time.auto-sync", on ? 1 : 0);
        if (on && !syncPid_) start_sync();
        rebuild();
    };
    Row* serverRow = row("globe", "Time server");
    ui::Select* servers = select(serverRow, 200);
    servers->add("Automatic").add("pool.ntp.org").add("time.cloudflare.com").add("time.google.com");
    int chosen = 0;
    for (int i = 1; i < 4; ++i) {
        if (std::strcmp(server, kTimeServers[i]) == 0) chosen = i;
    }
    servers->set_selected(chosen);
    servers->on_change = [this](int i) {
        is_set("time.server", kTimeServers[i]);
        if (is_get_int("time.auto-sync", 1) != 0 && !syncPid_) start_sync();
        rebuild();
    };
    // The zone: its cities and offset now under the title.
    const std::tz::Zone* current = std::tz::prefs().zone;
    const std::int64_t utc = static_cast<std::int64_t>(unix_ns() / 1000000000ull);
    char zoneDesc[128] = {};
    copy(zoneDesc, sizeof(zoneDesc), current->label);
    append(zoneDesc, sizeof(zoneDesc), " \xC2\xB7 ");
    char off[16] = {};
    std::tz::offset_text(off, sizeof(off), *current, utc);
    append(zoneDesc, sizeof(zoneDesc), off);
    if (current->rule != std::tz::None) append(zoneDesc, sizeof(zoneDesc), std::tz::is_dst(*current, utc) ? " (summer time)" : " (winter time)");
    Row* zoneRow = row("map-pin", "Time zone", zoneDesc);
    ui::Select* zones = select(zoneRow, 200);
    for (int i = 0; i < std::tz::kZoneCount; ++i) {
        zones->add(std::tz::kZones[i].name);
        if (&std::tz::kZones[i] == current) zones->set_selected(i);
    }
    zones->on_change = [this](int i) {
        is_set("time.zone", std::tz::kZones[i].name);
        rebuild();
    };
    Row* h24 = row("clock", "24-hour clock");
    toggle(h24, std::tz::prefs().h24)->on_change = [this](bool on) {
        is_set_int("time.24h", on ? 1 : 0);
        rebuild();
    };
    end_card();

    heading("Formats");
    begin_card();
    Row* date = row("calendar", "Date");
    ui::Label* sample = own(new ui::Label(date));
    sample->set_font(&mono12());
    sample->set_color(ui::theme().color("text/strong", ui::theme().text));
    sample->set_align(ui::AlignRight | ui::AlignMiddle);
    {
        const Civil c = civil(static_cast<std::uint64_t>(std::tz::local(utc)) * 1000000000ull);
        static const char* const kShort[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        static char text[24];
        text[0] = '\0';
        append_u64(text, sizeof(text), static_cast<std::uint64_t>(c.day));
        append(text, sizeof(text), " ");
        append(text, sizeof(text), kShort[c.month - 1]);
        append(text, sizeof(text), " ");
        append_u64(text, sizeof(text), static_cast<std::uint64_t>(c.year));
        sample->set_text(text);
    }
    place_right(date, sample, 120, 16);
    Row* week = row("calendar", "First day of week");
    ui::Select* first = select(week, 160);
    first->add("Monday").add("Sunday").set_selected(std::tz::prefs().sundayFirst ? 1 : 0);
    first->on_change = [this](int i) {
        is_set("time.week-start", i == 1 ? "sunday" : "monday");
        rebuild();
    };
    end_card();
}

ui::Switch* SettingsApp::user_toggle(Row* r, const char* key, bool fallback, bool invert) {
    char k[96];
    user_key(k, sizeof(k), key);
    const bool value = is_get_int(k, fallback ? 1 : 0) != 0;
    ui::Switch* sw = toggle(r, invert ? !value : value);
    sw->on_change = [this, key, invert](bool on) {
        char k2[96];
        user_key(k2, sizeof(k2), key);
        is_set_int(k2, (invert ? !on : on) ? 1 : 0);
        rebuild();
    };
    return sw;
}

// Accessibility (Figma Settings 12): vision, hearing, motion and interaction.
void SettingsApp::build_accessibility() {
    heading("Vision");
    begin_card();
    Row* size = row("type", "Text size", "The UI draws at one scale for now");
    size->set_unavailable(true);
    ui::Label* pct = own(new ui::Label(size, "100%"));
    pct->set_font(&ui::theme().fontSmall());
    pct->set_color(ui::theme().textDisabled);
    pct->set_align(ui::AlignRight | ui::AlignMiddle);
    place_right(size, pct, 34, 16);
    ui::Slider* slider = own(new ui::Slider(size));
    slider->set_range(80, 150).set_value(100);
    slider->set_enabled(false);
    place_right(size, slider, 200, 20);
    Row* contrast = row("contrast", "High contrast", "Coming in a future update");
    contrast->set_unavailable(true);
    toggle(contrast, false)->set_enabled(false);
    Row* magnifier = row("zoom-in", "Magnifier", "Coming in a future update");
    magnifier->set_unavailable(true);
    toggle(magnifier, false)->set_enabled(false);
    Row* pointer = row("mouse", "Pointer size");
    Segmented* sizes = own(new Segmented(pointer));
    sizes->add("Small").add("Medium").add("Large");
    char pk[96];
    user_key(pk, sizeof(pk), "pointer.size");
    long ps = is_get_int(pk, 1);
    sizes->set_selected(ps < 0 ? 0 : ps > 2 ? 2 : static_cast<int>(ps));
    place_right(pointer, sizes, sizes->width_needed(), 32);
    sizes->on_choose = [this](int i) {
        char k[96];
        user_key(k, sizeof(k), "pointer.size");
        is_set_int(k, i);
    };
    end_card();

    heading("Hearing");
    begin_card();
    Row* mono = row("headphones", "Mono audio", "Play both channels in each ear");
    toggle(mono, is_get_int("audio.mono", 0) != 0)->on_change = [this](bool on) {
        is_set_int("audio.mono", on ? 1 : 0);
        rebuild();
    };
    Row* flash = row("bell", "Flash the screen for alerts", "When a notification arrives");
    user_toggle(flash, "accessibility.flash", false);
    end_card();

    heading("Motion and interaction");
    begin_card();
    Row* motion = row("activity", "Reduce motion", "Windows and menus appear without animation");
    user_toggle(motion, "desktop.animations", true, true);
    Row* sticky = row("keyboard", "Sticky keys", "Coming in a future update");
    sticky->set_unavailable(true);
    toggle(sticky, false)->set_enabled(false);
    Row* reader = row("mic", "Screen reader", "Coming in a future update");
    reader->set_unavailable(true);
    toggle(reader, false)->set_enabled(false);
    end_card();
}

// Search results (Figma Settings 13): every setting that matches, grouped
// by where it lives; Enter opens the first.
void SettingsApp::build_search() {
    const ui::Theme& t = ui::theme();
    int ranked[64];
    const int found = rank_search(searchQuery_, ranked, 64);
    char line[128] = {};
    if (found == 0) {
        copy(line, sizeof(line), "No settings match.");
    } else {
        append_u64(line, sizeof(line), static_cast<std::uint64_t>(found));
        append(line, sizeof(line), found == 1 ? " setting matches. Press Enter to open it." : " settings match. Press Enter to open the first one.");
    }
    ui::Label* summary = own(new ui::Label(content(), line));
    summary->set_color(t.color("text/strong", t.text));
    summary->set_bounds({ columnX_, y_, columnWidth_, 20 });
    y_ += 20 + 6;
    int count = 0;
    const SearchEntry* entries = search_entries(&count);
    // The categories in the order their first result comes.
    const char* groups[16] = {};
    int groupCount = 0;
    auto category_of = [](const SearchEntry& e) -> const char* {
        const PageInfo* page = find_page(e.page);
        while (page && page->parent) page = find_page(page->parent);
        return page ? page->title : "Settings";
    };
    for (int i = 0; i < found; ++i) {
        const char* c = category_of(entries[ranked[i]]);
        bool have = false;
        for (int g = 0; g < groupCount; ++g) have = have || groups[g] == c;
        if (!have && groupCount < 16) groups[groupCount++] = c;
    }
    bool first = true;
    for (int g = 0; g < groupCount; ++g) {
        heading(groups[g]);
        begin_card();
        for (int i = 0; i < found; ++i) {
            const SearchEntry& e = entries[ranked[i]];
            if (category_of(e) != groups[g]) continue;
            // Where it is: the path after "Settings › <category> › ", else its page.
            char where[128] = {};
            const char* path = e.path;
            int arrows = 0;
            for (const char* q = path; *q; ++q) {
                if (q[0] == '\xE2' && q[1] == '\x80' && q[2] == '\xBA') {
                    if (++arrows == 2) {
                        path = q + 3;
                        while (*path == ' ') ++path;
                        break;
                    }
                }
            }
            if (arrows == 2 && *path) {
                copy(where, sizeof(where), path);
            } else {
                const PageInfo* page = find_page(e.page);
                copy(where, sizeof(where), page ? page->title : "");
            }
            Row* r = row(e.icon, e.title, where);
            r->set_link(true);
            const char* pageId = e.page;
            const char* title = e.title;
            r->on_click = [this, pageId, title] { navigate(pageId, true, title); };
            if (first) {
                r->set_highlight(true);
                first = false;
            }
        }
        end_card();
    }
    y_ += 12;
    ui::Label* hint = own(new ui::Label(content(), "Can\xE2\x80\x99t find it? Search also looks inside setting descriptions."));
    hint->set_font(&t.fontSmall());
    hint->set_color(t.textDim);
    hint->set_bounds({ columnX_ + 22, y_, columnWidth_ - 22, 16 });
    ui::ImageView* info = own(new ui::ImageView(content()));
    info->set_image(icon("info", t.textDim, 14));
    info->set_bounds({ columnX_, y_ + 1, 14, 14 });
    y_ += 24;
}

}  // namespace settings
