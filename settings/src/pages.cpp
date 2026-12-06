// Settings' pages (plans/settings-app.md §4): the table of pages, the search
// index, and each page's builder. A builder lays its cards out top to
// bottom with the shell's helpers (heading, status, begin_card/row/end_card,
// button, select); changes apply at once and rebuild the page.
#include "app.hpp"

#include <fcntl.h>
#include <instantos/accounts.h>
#include <instantos/clipboard.h>
#include <instantos/paths.h>
#include <instantos/settings.h>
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
    append(out, size, ", ");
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
    PAGE("system", "System", nullptr, "monitor", nullptr, &A::build_category),
    PAGE("display", "Display", "system", "monitor", "Resolution, graphics", &A::build_display),
    PAGE("sound", "Sound", "system", "volume-2", "Output, volume, latency", &A::build_sound),
    SOON("notifications", "Notifications", "system", "bell", "Alerts from apps and the system",
         "InstantOS has no notification service yet."),
    PAGE("power", "Power", "system", "power", "Restart, shut down", &A::build_power),
    PAGE("storage", "Storage", "system", "hard-drive", "Disks and how full they are", &A::build_storage),
    PAGE("clipboard", "Clipboard", "system", "clipboard", "Clipboard history (Super+V)", &A::build_clipboard),
    PAGE("about", "About", "system", "info", "Device specifications", &A::build_about),
    PAGE("devices", "Devices", nullptr, "keyboard", nullptr, &A::build_category),
    SOON("mouse", "Mouse", "devices", "mouse", "Pointer speed, buttons, scrolling",
         "The pointer's speed and buttons need settings in the input service."),
    SOON("keyboard", "Keyboard", "devices", "keyboard", "Repeat delay and rate",
         "The kernel's key repeat (500 ms, then every 33 ms) can't be changed yet."),
    SOON("usb", "USB", "devices", "plug", "Connected USB devices", "Listing USB devices needs a device list from the kernel."),
    PAGE("network", "Network & internet", nullptr, "network", nullptr, &A::build_network),
    PAGE("ethernet", "Ethernet", "network", "network", "Address, DNS, adapter", &A::build_ethernet),
    SOON("wifi", "Wi-Fi", "network", "wifi", "Wireless networks", "InstantOS has no Wi-Fi driver yet."),
    SOON("vpn", "VPN", "network", "shield", "Virtual private networks", "VPN support (WireGuard first) is planned."),
    SOON("proxy", "Proxy", "network", "globe", "Proxy server for apps", "Proxy settings aren't passed to apps yet."),
    PAGE("network-advanced", "Advanced network settings", "network", "sliders", "Properties, data usage, reset",
         &A::build_network_advanced),
    PAGE("personalization", "Personalization", nullptr, "brush", nullptr, &A::build_category),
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
    PAGE("time", "Time & language", nullptr, "globe", nullptr, &A::build_category),
    PAGE("datetime", "Date & time", "time", "clock", "Time sync, time zone", &A::build_datetime),
    SOON("language", "Language & region", "time", "globe", "Display language, formats",
         "InstantOS is in English (United States) only for now."),
    SOON("typing", "Typing", "time", "keyboard", "Keyboard layouts", "The kernel types the US layout only for now."),
    PAGE("accessibility", "Accessibility", nullptr, "accessibility", nullptr, &A::build_category),
    PAGE("visual-effects", "Visual effects", "accessibility", "sparkles", "Animation effects",
         &A::build_visual_effects),
    SOON("text-size", "Text size", "accessibility", "type", "Bigger text everywhere",
         "The UI library draws at one scale for now."),
    SOON("contrast", "Contrast themes", "accessibility", "moon", "High-contrast colours",
         "A high-contrast theme file is planned."),
    PAGE("privacy", "Privacy & security", nullptr, "shield", nullptr, &A::build_category),
    PAGE("screen-capture", "Screen capture", "privacy", "screen-share", "Apps that may see your screen",
         &A::build_screen_capture),
    SOON("firewall", "Firewall", "privacy", "shield", "Incoming connections",
         "A firewall is planned."),
    SOON("update", "Update & recovery", nullptr, "reload", nullptr,
         "Updates come with instant-install --update from the live image for now."),
};
#undef PAGE
#undef SOON

const SearchEntry kSearch[] = {
    { "Display", "display", "screen, monitor", "monitor" },
    { "Display resolution", "display", "resolution, mode, size", "monitor" },
    { "Scale", "display", "dpi, zoom, scaling", "monitor" },
    { "Presentation", "display", "graphics, gpu, flip, software, backend, display.cfg", "layers" },
    { "Sound", "sound", "audio, speakers", "volume-2" },
    { "Volume", "sound", "loud, quiet, mute", "volume-2" },
    { "Choose where to play sound", "sound", "output, speakers, headphones, device", "speaker" },
    { "Output latency", "sound", "delay, crackle, reaction time", "layers" },
    { "Choose a device for speaking or recording", "sound", "mic, microphone, input", "mic" },
    { "Restart", "power", "reboot", "reload" },
    { "Shut down", "power", "power off, turn off", "power" },
    { "Storage", "storage", "disk, space, free", "hard-drive" },
    { "Disks & volumes", "storage", "partitions, drives, ntfs, xtdrives", "hard-drive" },
    { "Clipboard history", "clipboard", "copy, paste, super+v", "clipboard" },
    { "Screen capture", "screen-capture", "screen sharing, recording, permission, privacy", "screen-share" },
    { "Apps that can see your screen", "screen-capture", "share screen, capture, allow, deny", "screen-share" },
    { "Clear clipboard data", "clipboard", "copy, paste", "clipboard" },
    { "Device specifications", "about", "cpu, processor, ram, memory, system info", "info" },
    { "Copy device specifications", "about", "info", "copy" },
    { "Network & internet", "network", "connection, online", "network" },
    { "Ethernet", "ethernet", "cable, wired, lan", "network" },
    { "IP assignment", "ethernet", "ip, dhcp, static, address, gateway", "network" },
    { "DNS servers", "ethernet", "dns, name server, resolver", "globe" },
    { "Lease", "ethernet", "dhcp, renew", "reload" },
    { "Turn off this adapter", "ethernet", "disable, disconnect", "power" },
    { "Hardware and connection properties", "network-advanced", "mac, ip, details", "info" },
    { "Data usage", "network-advanced", "bytes, traffic", "activity" },
    { "Network reset", "network-advanced", "reset, dhcp", "reload" },
    { "Background", "background", "wallpaper, picture, desktop", "image" },
    { "Choose your mode", "colors", "dark mode, light mode, theme", "moon" },
    { "Animation effects", "visual-effects", "motion, animations, fade, slide, reduce motion", "sparkles" },
    { "Accent colour", "colors", "accent color, highlight, theme, blue, teal, green, orange, rose, graphite, violet", "palette" },
    { "Show recently opened files", "start", "recent, start menu, history", "clock" },
    { "Clear recent files", "start", "recent, history, privacy", "clock" },
    { "Pinned apps", "start", "pins, start menu, pin, unpin", "layout-grid" },
    { "Where settings are kept", "about", "config, settings.conf, store", "info" },
    { "Installed apps", "installed-apps", "programs, applications, bundles", "layout-grid" },
    { "Your info", "your-info", "account, user, root, name", "user" },
    { "Password", "signin", "sign in, change password, login", "key" },
    { "Sign in automatically", "signin", "auto login, autologin", "key" },
    { "Add another user", "users", "account, new user, people", "users" },
    { "Date & time", "datetime", "clock, time", "clock" },
    { "Sync now", "datetime", "ntp, time server, sntp", "reload" },
    { "Time server", "datetime", "ntp, sntp", "globe" },
    { "Time zone", "datetime", "utc, zone", "globe" },
    { "Wi-Fi", "wifi", "wireless, wlan", "wifi" },
    { "Keyboard", "keyboard", "repeat, typing", "keyboard" },
    { "Mouse", "mouse", "pointer, cursor", "mouse" },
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

void SettingsApp::read_network() {
    netOk_ = net_get(&net_);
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
    }
    if (net) {
        std::NetConfig c = {};
        mix(net_get(&c));
        mix(c.generation);
        mix(c.linkUp);
    }
    if (!std::strcmp(id, "clipboard")) mix(ic_sequence());
    if (!std::strcmp(id, "start") || !std::strcmp(id, "background") || !std::strcmp(id, "screen-capture")) {
        mix(static_cast<std::uint64_t>(is_sequence()));
    }
    if (!std::strcmp(id, "datetime")) mix(syncPid_);
    return stamp;
}

void SettingsApp::page_tick() {
    if (clock_) {
        const Civil c = civil(unix_ns());
        char text[32];
        time_text(text, sizeof(text), c, true);
        clock_->set_text(text);
        if (clockDate_) {
            char date[64];
            date_text(date, sizeof(date), c);
            append(date, sizeof(date), " \xC2\xB7 UTC");
            clockDate_->set_text(date);
        }
    }
    if (syncPid_) check_sync();
}

// ---- Home ----------------------------------------------------------------------------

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
    // The device.
    std::SysStatsInfo stats = {};
    std::sys_stats(&stats);
    std::FBInfo fb = {};
    std::fb_info(&fb);
    char detail[160] = {};
    copy(detail, sizeof(detail), stats.cpuName[0] ? stats.cpuName : "Processor");
    append(detail, sizeof(detail), " \xC2\xB7 ");
    append_bytes(detail, sizeof(detail), stats.memTotalBytes);
    append(detail, sizeof(detail), " \xC2\xB7 ");
    append_u64(detail, sizeof(detail), fb.width);
    append(detail, sizeof(detail), " \xC3\x97 ");
    append_u64(detail, sizeof(detail), fb.height);
    StatusCard* device = status("monitor", t.accentSoft, t.accent, "InstantOS", detail, 96);
    ui::Button* about = own(new ui::Button(device, "About"));
    about->set_bounds({ columnWidth_ - 20 - 96, 32, 96, 32 });
    about->on_click = [this] { navigate("about"); };
    device->set_text_right(columnWidth_ - 128);

    // Four cards, two by two.
    const int gap = 12;
    const int w = (columnWidth_ - gap) / 2;
    const int h = 116;
    const int top = y_;
    auto card_at = [&](int i, const char* iconName, Color tile, Color glyph, const char* headline, const char* text) {
        StatusCard* card = own(new StatusCard(content()));
        card->set_icon(iconName, tile, glyph).set_headline(headline).set_detail(text);
        card->set_headline_font(&t.fontTitle()).set_align_top(true);
        card->set_bounds({ columnX_ + (i % 2) * (w + gap), top + (i / 2) * (h + gap), w, h });
        return card;
    };
    // Network.
    char net[96] = {};
    const bool connected = netOk_ && net_.linkUp && (net_.flags & std::NetConfigUp);
    if (!netOk_) {
        copy(net, sizeof(net), "No network adapter found");
    } else if (!net_.linkUp) {
        copy(net, sizeof(net), "Not connected: cable unplugged");
    } else if (!(net_.flags & std::NetConfigUp)) {
        copy(net, sizeof(net), "Getting an address\xE2\x80\xA6");
    } else {
        copy(net, sizeof(net), "Connected \xC2\xB7 ");
        append_ip(net, sizeof(net), net_.address);
    }
    StatusCard* network = card_at(0, "network", connected ? t.successSoft : t.subtle, connected ? t.success : t.textDim,
                                  "Ethernet", net);
    ui::Button* properties = own(new ui::Button(network, "Properties"));
    properties->set_style(ui::Button::Style::Ghost);
    properties->set_bounds({ 76, 70, 100, 30 });
    properties->on_click = [this] { navigate("ethernet"); };
    // Sound.
    char playing[64] = {};
    if (sound_.ok) {
        if (sound_.reply.streams) {
            append_u64(playing, sizeof(playing), sound_.reply.streams);
            append(playing, sizeof(playing), sound_.reply.streams == 1 ? " stream playing" : " streams playing");
        } else {
            copy(playing, sizeof(playing), sound_.reply.master_mute ? "Muted" : "Nothing playing");
        }
    } else {
        copy(playing, sizeof(playing), "No sound output found");
    }
    StatusCard* soundCard = card_at(1, "volume-2", t.accentSoft, t.accent, sound_.ok ? sound_.label : "Sound", playing);
    if (sound_.ok) {
        volume_ = own(new ui::Slider(soundCard));
        volume_->set_range(0, 100).set_value(static_cast<int>(sound_.reply.master_volume));
        volume_->set_bounds({ 76, 70, w - 76 - 70, 30 });
        volumeText_ = own(new ui::Label(soundCard));
        volumeText_->set_font(&t.fontMedium());
        volumeText_->set_align(ui::AlignRight | ui::AlignMiddle);
        volumeText_->set_bounds({ w - 64, 70, 44, 30 });
        char pct[8] = {};
        append_u64(pct, sizeof(pct), sound_.reply.master_volume);
        append(pct, sizeof(pct), "%");
        volumeText_->set_text(pct);
        volume_->on_change = [this](int v) {
            set_volume(v, v > 0 && sound_.reply.master_mute ? 0 : -1);
            char text[8] = {};
            append_u64(text, sizeof(text), static_cast<std::uint64_t>(v));
            append(text, sizeof(text), "%");
            if (volumeText_) volumeText_->set_text(text);
        };
        volume_->on_release = [this](int) { stamp_ = page_stamp(); };
    } else {
        ui::Button* go = own(new ui::Button(soundCard, "Sound settings"));
        go->set_style(ui::Button::Style::Ghost);
        go->set_bounds({ 76, 70, 130, 30 });
        go->on_click = [this] { navigate("sound"); };
    }
    // Storage.
    FsStats fs = {};
    if (fs_stats("/", &fs)) {
        char free[96] = {};
        append_bytes(free, sizeof(free), fs.freeBlocks * fs.blockSize);
        append(free, sizeof(free), " free of ");
        append_bytes(free, sizeof(free), fs.totalBlocks * fs.blockSize);
        StatusCard* storage = card_at(2, "hard-drive", t.accentSoft, t.accent, "Storage", free);
        storage->set_bar(static_cast<int>((fs.totalBlocks - fs.freeBlocks) * 1000 / fs.totalBlocks));
    } else {
        StatusCard* storage = card_at(2, "hard-drive", t.subtle, t.textDim, "Storage", "The live image: nothing is on a disk");
        ui::Button* go = own(new ui::Button(storage, "Disks"));
        go->set_style(ui::Button::Style::Ghost);
        go->set_bounds({ 76, 70, 80, 30 });
        go->on_click = [this] { navigate("storage"); };
    }
    // Date & time.
    const Civil c = civil(unix_ns());
    char clock[16];
    time_text(clock, sizeof(clock), c, false);
    char date[64];
    date_text(date, sizeof(date), c);
    StatusCard* time = card_at(3, "clock", t.accentSoft, t.accent, clock, date);
    ui::Button* go = own(new ui::Button(time, "Date & time"));
    go->set_style(ui::Button::Style::Ghost);
    go->set_bounds({ 76, 70, 110, 30 });
    go->on_click = [this] { navigate("datetime"); };
    y_ = top + 2 * h + gap + 16;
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

void SettingsApp::build_display() {
    const ui::Theme& t = ui::theme();
    std::FBInfo fb = {};
    std::fb_info(&fb);
    char headline[64] = "Display \xC2\xB7 ";
    append_u64(headline, sizeof(headline), fb.width);
    append(headline, sizeof(headline), " \xC3\x97 ");
    append_u64(headline, sizeof(headline), fb.height);
    status("monitor", t.accentSoft, t.accent, headline, "The firmware's display mode (UEFI GOP)", 96);

    heading("Scale & layout");
    begin_card();
    Row* scale = row("monitor", "Scale");
    unavailable(scale, "Coming in a future update: apps draw at 100 % for now");
    scale->set_value("100%");
    Row* resolution = row("monitor", "Display resolution");
    unavailable(resolution, "Not available on this system: the firmware's display mode is in use");
    char mode[32] = {};
    append_u64(mode, sizeof(mode), fb.width);
    append(mode, sizeof(mode), " \xC3\x97 ");
    append_u64(mode, sizeof(mode), fb.height);
    resolution->set_value(mode);
    Row* night = row("moon", "Night light");
    unavailable(night, "Coming in a future update: it needs a gamma ramp in the compositor");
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

void SettingsApp::build_sound() {
    const ui::Theme& t = ui::theme();
    read_sound();
    if (!sound_.ok) {
        status("volume-x", t.subtle, t.textDim, "No sound output found",
               "Plug in speakers or headphones, or check that audio-manager runs", 96);
    } else {
        char detail[96] = {};
        if (sound_.reply.streams) {
            copy(detail, sizeof(detail), "Playing \xC2\xB7 48 kHz stereo \xC2\xB7 ");
            append_u64(detail, sizeof(detail), sound_.reply.streams);
            append(detail, sizeof(detail), sound_.reply.streams == 1 ? " stream" : " streams");
        } else {
            copy(detail, sizeof(detail), sound_.reply.master_mute ? "Muted \xC2\xB7 48 kHz stereo" : "Idle \xC2\xB7 48 kHz stereo");
        }
        StatusCard* card = status(sound_.reply.master_mute ? "volume-x" : "volume-2", t.accentSoft, t.accent,
                                  sound_.label, detail, 96);
        const int w = columnWidth_;
        const bool muted = sound_.reply.master_mute != 0;
        ui::Button* mute = own(new ui::Button(card, muted ? "Unmute" : "Mute"));
        mute->set_icon(icon(muted ? "volume-x" : "volume-2", t.text, 16));
        mute->set_bounds({ w - 20 - 104, 32, 104, 32 });
        mute->on_click = [this, muted] {
            set_volume(-1, muted ? 0 : 1);
            rebuild();
        };
        volumeText_ = own(new ui::Label(card));
        volumeText_->set_font(&t.fontMedium());
        volumeText_->set_align(ui::AlignRight | ui::AlignMiddle);
        volumeText_->set_bounds({ w - 20 - 104 - 56, 32, 44, 32 });
        char pct[8] = {};
        append_u64(pct, sizeof(pct), sound_.reply.master_volume);
        append(pct, sizeof(pct), "%");
        volumeText_->set_text(pct);
        const int sliderWidth = w > 700 ? 220 : 140;
        volume_ = own(new ui::Slider(card));
        volume_->set_range(0, 100).set_value(static_cast<int>(sound_.reply.master_volume));
        volume_->set_bounds({ w - 20 - 104 - 64 - sliderWidth, 32, sliderWidth, 32 });
        volume_->on_change = [this](int v) {
            set_volume(v, v > 0 && sound_.reply.master_mute ? 0 : -1);
            char text[8] = {};
            append_u64(text, sizeof(text), static_cast<std::uint64_t>(v));
            append(text, sizeof(text), "%");
            if (volumeText_) volumeText_->set_text(text);
        };
        volume_->on_release = [this](int) { rebuild(); };
        card->set_text_right(w - 20 - 104 - 64 - sliderWidth - 12);
    }

    heading("Output");
    begin_card();
    Row* output = row("speaker", "Choose where to play sound", "Auto picks the device you plugged in last");
    ui::Select* devices = select(output, 280);
    char autoText[96] = "Auto";
    if (sound_.ok && sound_.reply.device_auto && sound_.label[0]) {
        append(autoText, sizeof(autoText), " \xC2\xB7 ");
        append(autoText, sizeof(autoText), sound_.label);
    }
    devices->add(autoText);
    int chosen = 0;
    for (int i = 0; i < sound_.count; ++i) {
        devices->add(sound_.names[i]);
        if (sound_.ok && !sound_.reply.device_auto && sound_.reply.device == sound_.slots[i]) chosen = i + 1;
    }
    devices->set_selected(chosen);
    devices->set_enabled(sound_.count > 0);
    devices->on_change = [this](int i) {
        ia_reply reply = {};
        ia_set_device(i == 0 ? IA_KEEP : sound_.slots[i - 1], &reply);
        rebuild();
    };
    if (sound_.count == 0) unavailable(output, "No sound output found");
    end_card();

    heading("Input");
    begin_card();
    Row* input = row("mic", "Choose a device for speaking or recording");
    unavailable(input, "Coming in a future update: recording needs the capture path");
    ui::Select* none = select(input, 280);
    none->add("None").set_selected(0);
    none->set_enabled(false);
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
    Row* restart = row("reload", "Restart", "Closes every app and starts InstantOS again");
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
    unavailable(row("moon", "Sleep after"), "Coming in a future update: InstantOS doesn't sleep yet");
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
               "Nothing is kept on a disk: install InstantOS to keep your files", 96);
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
    note("The first time an app wants to see your screen (to share or record it), InstantOS asks you. "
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
    status("info", t.accentSoft, t.accent, "InstantOS", "Development build", 96);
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
        char text[512] = "InstantOS (development build)\nProcessor: ";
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
        copy(detail, ds, "InstantOS knows e1000, rtl8169, virtio-net, vmxnet3, PCnet and USB CDC-ECM");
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
    status("network", connected ? t.successSoft : t.subtle, connected ? t.success : t.textDim, headline, detail, 96);
    begin_card();
    Row* ethernet = row("network", "Ethernet", "Address, DNS, adapter");
    link(ethernet, "ethernet");
    ethernet->set_value(!netOk_ ? "No adapter" : connected ? "Connected" : "Not connected");
    unavailable(row("wifi", "Wi-Fi"), "No Wi-Fi adapter found: InstantOS has no Wi-Fi driver yet");
    unavailable(row("shield", "VPN"), "Coming in a future update");
    unavailable(row("globe", "Proxy"), "Coming in a future update");
    link(row("sliders", "Advanced network settings", "Properties, data usage, network reset"), "network-advanced");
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
        append(detail, sizeof(detail), net_.device[0] ? net_.device : "unknown");
        if (hasMac_) {
            char mac[24];
            mac_text(mac, sizeof(mac), mac_);
            append(detail, sizeof(detail), " \xC2\xB7 ");
            append(detail, sizeof(detail), mac);
        }
        if (!net_.linkUp) append(detail, sizeof(detail), " \xC2\xB7 cable unplugged");
    }
    StatusCard* card = status("network", connected ? t.successSoft : t.subtle, connected ? t.success : t.textDim,
                              headline, detail, 96);
    if (!netOk_) return;
    ui::Button* copyDetails = own(new ui::Button(card, "Copy details"));
    copyDetails->set_icon(icon("copy", t.text, 16));
    copyDetails->set_bounds({ columnWidth_ - 20 - 132, 32, 132, 32 });
    copyDetails->on_click = [this] {
        char text[512] = "Ethernet\nDriver: ";
        append(text, sizeof(text), net_.device);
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
    value_row("Driver", netOk_ && net_.device[0] ? net_.device : "None");
    char text[64] = {};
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

void SettingsApp::build_apps() {
    static ui::AppManifest manifests[32];
    int count = 0;
    char userApps[160];
    copy(userApps, sizeof(userApps), home_dir());
    append(userApps, sizeof(userApps), "/Apps");
    const char* roots[] = { INSTANTOS_APPS_DIR, userApps };
    for (const char* rootDir : roots) {
        static std::DirEntry found[32];
        const std::uint64_t n = std::readdir(rootDir, found, 32);
        for (std::uint64_t i = 0; n != fail && i < n && count < 32; ++i) {
            if (found[i].name[0] == '.') continue;
            char dir[256];
            copy(dir, sizeof(dir), rootDir);
            append(dir, sizeof(dir), "/");
            append(dir, sizeof(dir), found[i].name);
            if (manifests[count].load(dir)) ++count;
        }
    }
    // By name.
    int order[32];
    for (int i = 0; i < count; ++i) order[i] = i;
    for (int i = 1; i < count; ++i) {
        const int v = order[i];
        int j = i;
        while (j > 0) {
            const char* a = manifests[order[j - 1]].name;
            const char* b = manifests[v].name;
            int k = 0;
            while (a[k] && lower(a[k]) == lower(b[k])) ++k;
            if (lower(a[k]) <= lower(b[k])) break;
            order[j] = order[j - 1];
            --j;
        }
        order[j] = v;
    }
    char headline[48] = {};
    append_u64(headline, sizeof(headline), static_cast<std::uint64_t>(count));
    append(headline, sizeof(headline), count == 1 ? " app" : " apps");
    note(headline, ui::theme().textDim);
    begin_card();
    for (int i = 0; i < count; ++i) {
        const ui::AppManifest& m = manifests[order[i]];
        Row* r = row(m.icon[0] ? m.icon : "app", m.name, m.description[0] ? m.description : m.dir);
        const char* launch = m.launch;
        button(r, "Open")->on_click = [launch] { spawn(launch); };
    }
    if (count == 0) unavailable(row("layout-grid", "No apps"), "There are no bundles in /Apps");
    end_card();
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
    const char* const argv[] = { "/bin/sntp", "-s", nullptr };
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
            char text[96] = "Last synced: today ";
            char clock[16];
            time_text(clock, sizeof(clock), civil(unix_ns()), false);
            append(text, sizeof(text), clock);
            copy(syncStatus_, sizeof(syncStatus_), text);
        } else {
            copy(syncStatus_, sizeof(syncStatus_), "Couldn't reach the time server");
        }
        rebuild();
    } else if (std::gettime() - syncStarted_ > 20000) {
        std::kill(syncPid_, 9);
        std::wait(syncPid_, &status, 0);
        syncPid_ = 0;
        copy(syncStatus_, sizeof(syncStatus_), "The time server didn't answer");
        rebuild();
    }
}

void SettingsApp::build_datetime() {
    const ui::Theme& t = ui::theme();
    read_network();
    StatusCard* card = own(new StatusCard(content()));
    card->set_bounds({ columnX_, y_, columnWidth_, 108 });
    clock_ = own(new ui::Label(card));
    clock_->set_font(clockFont_.valid() ? &clockFont_ : &t.fontHeading());
    clock_->set_bounds({ 24, 14, columnWidth_ - 48, 56 });
    clockDate_ = own(new ui::Label(card));
    clockDate_->set_font(&t.fontSmall());
    clockDate_->set_color(&ui::Theme::textDim);
    clockDate_->set_bounds({ 24, 72, columnWidth_ - 48, 20 });
    y_ += 108 + 16;
    page_tick();

    char server[48] = {};
    if (net_.ntpServer) append_ip(server, sizeof(server), net_.ntpServer);
    else copy(server, sizeof(server), "pool.ntp.org");
    begin_card();
    Row* automatic = row("reload", "Set time automatically", "Asks a time server when the network comes up");
    automatic->set_value("On");
    Row* sync = row("clock", "Sync now", syncStatus_[0] ? syncStatus_ : "Asks the time server now and sets the clock");
    ui::Button* b = button(sync, syncPid_ ? "Syncing\xE2\x80\xA6" : "Sync now");
    b->set_enabled(syncPid_ == 0);
    b->on_click = [this] {
        start_sync();
        rebuild();
    };
    Row* timeServer = row("globe", "Time server", "Option 42 from your network, otherwise pool.ntp.org");
    timeServer->set_value(server);
    end_card();

    heading("Time zone");
    begin_card();
    Row* zone = row("globe", "Time zone");
    unavailable(zone, "Coming in a future update: InstantOS keeps time in UTC for now");
    zone->set_value("(UTC) Coordinated Universal Time");
    Row* rtc = row("hard-drive", "Hardware clock keeps");
    unavailable(rtc, "Coming in a future update: the clock is read as UTC at boot");
    rtc->set_value("UTC");
    end_card();
}

}  // namespace settings
