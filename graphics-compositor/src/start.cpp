// The start menu (plans/start-menu.md; Aster, Figma 01c/01d): what the start
// button, a tap of Super or Ctrl+Esc opens. The compositor draws it, as the
// taskbar and the tray popup, so it opens at once above every window.
//
// Three views on one 600 x 620 card above the taskbar's left end:
//   Main      the search box, Pinned (a grid of the apps in /Apps and ~/Apps
//             the default list names), "All apps", and the footer: the
//             account, Files, Settings and the power menu.
//   All apps  every app bundle, alphabetical, a letter heading each group.
//   Search    typing goes to the search box from anywhere in the menu: apps
//             (name, then app.json's "keywords"), files under the home folder
//             (names, three levels, newest first), and "> command", which runs
//             in a new Terminal; the left pane lists them, the right pane
//             acts on the selected one.
// Not yet (they wait for the settings store, a recent-files store and the
// Settings app's index): Recent, pins that can be changed, settings results,
// the context menus, and the motion.
#include "common.hpp"
#include <timezone.hpp>

#include <instantos/clipboard.h>
#include <instantos/paths.h>
#include <stdlib.h>
#include <ui/app.hpp>

// std::Stat is the kernel's; mlibc's <sys/stat.h> makes st_mtime a macro.
#ifdef st_mtime
#undef st_mtime
#endif

bool gStartOpen = false;

namespace {

constexpr int kWidth = 680;
constexpr int kHeight = 620;
#ifdef ZANDEX_HOSTED
constexpr int kMaxApps = 256;     // (the host system's programs)
#else
constexpr int kMaxApps = 48;
#endif
constexpr int kMaxPinned = 16;
constexpr int kCellH = 104;     // a pinned cell (96) and the gap below it
constexpr int kListTop = 120;     // All apps: the first row
constexpr int kListRow = 48;      // a row and the gap below it
constexpr int kMaxFiles = 1500;   // names the file search walks at most
constexpr int kMaxResults = 24;

// The pinned apps by default, in the design's order (Figma 03 Launcher):
// the first installed bundle of each choice; apps not installed are left out.
const char* const kDefaultPins[][2] = {
    { "Files", nullptr },  { "Terminal", nullptr }, { "Ladybird", "Browser" }, { "Store", nullptr },
    { "Music", nullptr },  { "Settings", nullptr }, { "Photos", nullptr },     { "Mail", nullptr },
    { "Calendar", nullptr }, { "Notes", "Notepad" }, { "Calculator", nullptr }, { "System monitor", "Task Manager" },
};

enum class View { Main, AllApps, Search };

// What has the keyboard's focus in the main view.
enum class Focus { Search, Pinned, AllAppsButton, Account, LockButton, SettingsButton, Power };

struct App {
    char name[64];
    char note[48];
    char keywords[160];
    char description[192];
    char launch[256];
    char dir[256];
    char icon[256];
    char window[64];   // the title of its windows
    ui::Image tile;    // 24 px in the accent: the grid, best match
    ui::Image row;     // 18 px in the accent: the lists
    ui::Image big;     // 36 px: the search preview
    bool iconsLoaded;
};

struct FileEntry {
    char path[256];
    const char* name;   // into path
    std::uint64_t mtime;
    bool folder;
};

enum class ResultKind { App, File, Folder, Command, RunInTerminal, SearchFiles, Setting, Web };

struct Result {
    ResultKind kind;
    int app;              // ResultKind::App
    int file;             // File, Folder
    int setting;          // Setting: in kSettings
    int score;
    int matchAt, matchLength;   // in the name, for the highlight
};

enum class Action { Open, OpenNew, OpenLocation, CopyPath, Run };

// The Settings app's search index (the same table its own search uses), for
// the launcher's Settings results.
struct SettingEntry {
    const char* title;
    const char* page;
    const char* words;
    const char* icon;
    const char* path;   // "Settings > Apps > Defaults"
};
const SettingEntry kSettings[] = {
#include "../../settings/src/search_index.inc"
};
constexpr int kSettingCount = static_cast<int>(sizeof(kSettings) / sizeof(kSettings[0]));

App gApps[kMaxApps];
int gAppCount = 0;
int gOrder[kMaxApps];      // gApps by name
int gPinned[kMaxPinned];
int gPinnedCount = 0;
// Recently opened files (settings-manager's recent.files.N), shown under
// Pinned unless start.show-recent is 0.
constexpr int kMaxRecent = 6;
char gRecent[kMaxRecent][IS_VALUE_MAX];
int gRecentCount = 0;
// The right-click menu on an app: Pin to Start, Unpin from Start, Move to front.
enum class MenuAction { Pin, Unpin, Front };
bool gMenuOpen = false;
int gMenuApp = -1;
int gMenuX = 0, gMenuY = 0;   // relative to the card
MenuAction gMenuActions[3];
int gMenuCount = 0;
bool gHasSettings = false;

FileEntry* gFiles = nullptr;   // the home folder's names, made at the first search of an opening
int gFileCount = 0;
bool gFilesWalked = false;

View gView = View::Main;
Focus gFocus = Focus::Search;
int gPinnedFocus = 0;
bool gFocusVisible = false;    // the keyboard moved it: the ring shows
char gQuery[128] = {};
std::size_t gQueryLength = 0;
Result gResults[kMaxResults];
int gResultCount = 0;
int gSelected = 0;             // the selected result
bool gInActions = false;       // Tab moved into the preview's actions
int gAction = 0;
int gListTop = 0;              // All apps: the first row shown
int gListFocus = 0;
std::uint64_t gJumpMs = 0;     // All apps: when the last letter jumped
char gJump[4] = {};
bool gPowerOpen = false;
bool gAccountOpen = false;
bool gConfirmLive = false;     // "Changes on the live system are lost" for Restart/Shut down
int gConfirmAction = 0;        // 1 restart, 2 shut down
int gHover = -1;               // what the pointer is over (a hit code, below)
std::uint64_t gGeneration = 1;

// Icons of the menu's own (lazily).
struct Icons {
    bool loaded = false;
    ui::Image search, chevron, back, folder, gear, power, file, fileDim, folderAccent, external, logOut, restart,
        terminal, copy, plus, close, lock, users;
    // Figma "03 Launcher": the field's 18 px search, the headers' 14 px
    // chevron, the footer's 16 px buttons, Recent's 16 px kinds.
    ui::Image fieldSearch, chevronSmall, footGear, footLock, footPower, recentText, recentImage, recentCode,
        recentFolder, recentFile;
} gIcons;

bool live_system();

// ---- text helpers ---------------------------------------------------------

void copy(char* out, std::size_t size, const char* text) {
    std::size_t n = 0;
    for (; text && text[n] && n + 1 < size; ++n) out[n] = text[n];
    out[n] = '\0';
}
void append(char* out, std::size_t size, const char* text) {
    std::size_t n = std::strlen(out);
    for (; text && *text && n + 1 < size; ++text) out[n++] = *text;
    out[n] = '\0';
}
// The last `c` in `text`, or nullptr.
const char* last_of(const char* text, char c) {
    const char* at = nullptr;
    for (; *text; ++text) {
        if (*text == c) at = text;
    }
    return at;
}
char* last_of(char* text, char c) { return const_cast<char*>(last_of(static_cast<const char*>(text), c)); }
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// Where `needle` (lower case) is in `hay`, ignoring case; -1 when not.
int find_ci(const char* hay, const char* needle) {
    const std::size_t n = std::strlen(needle);
    if (n == 0) return 0;
    for (int i = 0; hay[i]; ++i) {
        std::size_t k = 0;
        while (k < n && hay[i + k] && lower(hay[i + k]) == needle[k]) ++k;
        if (k == n) return i;
    }
    return -1;
}
bool word_start(const char* text, int at) {
    if (at == 0) return true;
    const char c = text[at - 1];
    return c == ' ' || c == '-' || c == '_' || c == '.' || c == '/';
}

// The signed-in account's home (the compositor itself runs as root).
const char* home_dir() {
    if (const char* home = session_home()) return home;
    const char* home = getenv("HOME");
    return home && home[0] == '/' ? home : "/root";
}

bool is_dir(const char* path) {
    std::Stat st = {};
    return std::stat(path, &st) != fail && (st.st_mode & 0170000) == 0040000;
}

void changed() { ++gGeneration; }

// ---- the catalog --------------------------------------------------------------

void add_bundles(const char* root) {
    constexpr std::uint64_t kEntries = kMaxApps > 64 ? kMaxApps : 64;
    static std::DirEntry entries[kEntries];
    const std::uint64_t n = std::readdir(root, entries, kEntries);
    if (n == fail) return;
    static ui::AppManifest manifest;
    for (std::uint64_t i = 0; i < n && gAppCount < kMaxApps; ++i) {
        if (entries[i].name[0] == '.') continue;
        char dir[256] = {};
        copy(dir, sizeof(dir), root);
        append(dir, sizeof(dir), "/");
        append(dir, sizeof(dir), entries[i].name);
        if (!manifest.load(dir)) continue;
        bool known = false;
        for (int a = 0; a < gAppCount && !known; ++a) known = std::strcmp(gApps[a].name, manifest.name) == 0;
        if (known) continue;   // ~/Apps after /Apps: the system's wins
        App& app = gApps[gAppCount++];
        copy(app.name, sizeof(app.name), manifest.name);
        copy(app.note, sizeof(app.note), manifest.note);
        copy(app.keywords, sizeof(app.keywords), manifest.keywords);
        copy(app.description, sizeof(app.description), manifest.description);
        copy(app.launch, sizeof(app.launch), manifest.launch);
        copy(app.window, sizeof(app.window), manifest.window);
        copy(app.dir, sizeof(app.dir), manifest.dir);
        copy(app.icon, sizeof(app.icon), manifest.icon);
        app.iconsLoaded = false;
    }
}

int app_named(const char* name) {
    for (int a = 0; a < gAppCount; ++a) {
        if (std::strcmp(gApps[a].name, name) == 0) return a;
    }
    // The bundle's folder name too ("Wallpapers" is also the folder of
    // "Background Switcher" were it renamed).
    for (int a = 0; a < gAppCount; ++a) {
        const char* slash = last_of(gApps[a].dir, '/');
        if (slash && std::strcmp(slash + 1, name) == 0) return a;
    }
    return -1;
}

int compare_names(const char* a, const char* b) {
    for (;; ++a, ++b) {
        const char x = lower(*a), y = lower(*b);
        if (x != y || !x) return x - y;
    }
}

void load_catalog() {
    gAppCount = 0;
    add_bundles(INSTANTOS_APPS_DIR);
    char userApps[256] = {};
    copy(userApps, sizeof(userApps), home_dir());
    append(userApps, sizeof(userApps), "/Apps");
    add_bundles(userApps);
    for (int i = 0; i < gAppCount; ++i) gOrder[i] = i;
    for (int i = 1; i < gAppCount; ++i) {
        const int v = gOrder[i];
        int j = i;
        while (j > 0 && compare_names(gApps[gOrder[j - 1]].name, gApps[v].name) > 0) {
            gOrder[j] = gOrder[j - 1];
            --j;
        }
        gOrder[j] = v;
    }
    gPinnedCount = 0;
    // The pins as the user left them (start.pins: names, comma-separated;
    // empty: none), else the defaults.
    char pins[IS_VALUE_MAX] = {};
    char pinsKey[96];
    user_key(pinsKey, sizeof(pinsKey), "start.pins");
    if (is_get(pinsKey, pins, sizeof(pins)) >= 0) {
        const char* p = pins;
        while (*p && gPinnedCount < kMaxPinned) {
            char name[64] = {};
            std::size_t n = 0;
            while (*p && *p != ',' && n + 1 < sizeof(name)) name[n++] = *p++;
            while (*p && *p != ',') ++p;
            if (*p == ',') ++p;
            const int a = n ? app_named(name) : -1;
            bool dup = false;
            for (int i = 0; i < gPinnedCount; ++i) dup = dup || gPinned[i] == a;
            if (a >= 0 && !dup) gPinned[gPinnedCount++] = a;
        }
    } else {
        for (const auto& choice : kDefaultPins) {
            int a = app_named(choice[0]);
            if (a < 0 && choice[1]) a = app_named(choice[1]);
            if (a >= 0 && gPinnedCount < kMaxPinned) gPinned[gPinnedCount++] = a;
        }
    }
    gHasSettings = app_named("Settings") >= 0;
    // Recent files that are still there.
    gRecentCount = 0;
    char showKey[96];
    user_key(showKey, sizeof(showKey), "start.show-recent");
    if (is_get_int(showKey, 1) != 0) {
        for (int i = 0; i < 20 && gRecentCount < kMaxRecent; ++i) {
            char key[96];
            user_key(key, sizeof(key), "recent.files.");
            char number[4] = { static_cast<char>('0' + i / 10), static_cast<char>('0' + i % 10), 0, 0 };
            append(key, sizeof(key), i < 10 ? number + 1 : number);
            if (is_get(key, gRecent[gRecentCount], sizeof(gRecent[0])) <= 0) continue;
            std::Stat st = {};
            if (std::stat(gRecent[gRecentCount], &st) != fail) ++gRecentCount;
        }
    }
}

// start.pins from gPinned.
void save_pins() {
    char pins[IS_VALUE_MAX] = {};
    for (int i = 0; i < gPinnedCount; ++i) {
        if (i) append(pins, sizeof(pins), ",");
        append(pins, sizeof(pins), gApps[gPinned[i]].name);
    }
    char key[96];
    user_key(key, sizeof(key), "start.pins");
    is_set(key, pins);
}

void tinted(ui::Image& image, const char* path, int size, ui::Color color) {
    if (image.load_svg(path, size, size)) image.tint(color);
}

void icon(ui::Image& image, const char* name, int size, ui::Color color) {
    char path[160] = INSTANTOS_ICONS_DIR;
    append(path, sizeof(path), name);
    append(path, sizeof(path), ".svg");
    tinted(image, path, size, color);
}

void load_icons() {
    if (gIcons.loaded) return;
    const ui::Theme& t = ui::theme();
    icon(gIcons.search, "search", 16, t.textDim);
    icon(gIcons.chevron, "chevron", 16, t.text);
    icon(gIcons.back, "back", 16, t.text);
    icon(gIcons.folder, "folder", 18, t.text);
    icon(gIcons.gear, "settings", 18, t.text);
    icon(gIcons.power, "power", 18, t.text);
    icon(gIcons.file, "file", 20, t.kindFile);
    icon(gIcons.fileDim, "file", 18, t.kindFile);
    icon(gIcons.folderAccent, "folder", 20, t.kindFolder);
    icon(gIcons.external, "external-link", 16, t.text);
    icon(gIcons.logOut, "log-out", 18, t.text);
    icon(gIcons.restart, "reload", 18, t.text);
    icon(gIcons.terminal, "terminal", 20, t.kindProgram);
    icon(gIcons.copy, "file-plus", 16, t.text);
    icon(gIcons.plus, "plus", 16, t.text);
    icon(gIcons.close, "close", 16, t.text);
    icon(gIcons.lock, "lock", 18, t.text);
    icon(gIcons.users, "users", 18, t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    icon(gIcons.fieldSearch, "search", 18, t.textDim);
    icon(gIcons.chevronSmall, "chevron-right", 14, strong);
    icon(gIcons.footGear, "settings", 16, strong);
    icon(gIcons.footLock, "lock", 16, strong);
    icon(gIcons.footPower, "power", 16, strong);
    icon(gIcons.recentText, "file-text", 16, strong);
    icon(gIcons.recentImage, "image", 16, t.color("app/violet", t.accent));
    icon(gIcons.recentCode, "code", 16, t.color("app/green", t.accent));
    icon(gIcons.recentFolder, "folder", 16, t.color("app/blue", t.accent));
    icon(gIcons.recentFile, "file", 16, strong);
    gIcons.loaded = true;
}

// An app's colour (the theme's app/* tokens; Figma "Screens · Shell", 03
// Launcher), by its name; the accent for one the design gives none.
ui::Color app_colour(const App& app) {
    struct Pick { const char* name; const char* token; };
    static const Pick kPicks[] = {
        { "Terminal", "app/green" },   { "Files", "app/blue" },      { "Wallpapers", "app/orange" },
        { "Cube", "app/violet" },      { "Tiles", "app/coral" },     { "Notepad", "app/yellow" },   { "Notes", "app/yellow" },
        { "System", "app/green" },     { "Music", "app/coral" },     { "Photos", "app/orange" },
        { "Calendar", "app/coral" },   { "Calculator", "app/orange" }, { "Clock", "app/blue" },
        { "Mail", "app/blue" },        { "Weather", "app/yellow" },
        { "Task", "app/green" },       { "Settings", "text/strong" }, { "Store", "app/violet" },
        { "Install", "app/blue" },     { "NetSurf", "app/teal" },    { "Ladybird", "app/teal" },
        { "Chromium", "app/teal" },    { "Browser", "app/teal" },
    };
    const ui::Theme& t = ui::theme();
    for (const Pick& pick : kPicks) {
        std::size_t n = 0;
        while (pick.name[n] && pick.name[n] == app.name[n]) ++n;
        if (pick.name[n] == 0) return t.color(pick.token, t.accent);
    }
    return t.accent;
}

void app_icons(App& app) {
    if (app.iconsLoaded) return;
    const ui::Theme& t = ui::theme();
    const ui::Color colour = app_colour(app);
    char path[256] = {};
    copy(path, sizeof(path), app.icon);
    if (!path[0]) {
        copy(path, sizeof(path), INSTANTOS_ICONS_DIR "app.svg");
    }
    // A picture (PNG) keeps its own colours.
    const std::size_t length = std::strlen(path);
    if (length > 4 && std::strcmp(path + length - 4, ".png") == 0) {
        ui::Image picture;
        if (picture.load(path)) {
            app.tile.scaled_from(picture, 24, 24);
            app.row.scaled_from(picture, 18, 18);
            app.big.scaled_from(picture, 36, 36);
            app.iconsLoaded = true;
            return;
        }
        copy(path, sizeof(path), INSTANTOS_ICONS_DIR "app.svg");
    }
    tinted(app.tile, path, 24, colour);
    tinted(app.row, path, 18, colour);
    tinted(app.big, path, 36, colour);
    (void)t;
    app.iconsLoaded = true;
}

// ---- files under home -----------------------------------------------------

void walk(const char* dir, int depth) {
    if (depth > 3 || gFileCount >= kMaxFiles) return;
    static std::DirEntry entries[256];
    const std::uint64_t n = std::readdir(dir, entries, 256);
    if (n == fail) return;
    // Copied first: the recursion reuses the buffer.
    struct Name { char name[96]; bool folder; };
    Name* names = new Name[n ? n : 1];
    std::uint64_t count = 0;
    for (std::uint64_t i = 0; i < n; ++i) {
        // Hidden names (dot files: ~/.cache, ~/.config) only for a query
        // that starts with a dot; the walk leaves them out altogether.
        if (entries[i].name[0] == '.') continue;
        if (std::strlen(entries[i].name) >= sizeof(names[0].name)) continue;
        copy(names[count].name, sizeof(names[count].name), entries[i].name);
        names[count].folder = entries[i].type == std::FileType::Directory;
        ++count;
    }
    for (std::uint64_t i = 0; i < count && gFileCount < kMaxFiles; ++i) {
        FileEntry& f = gFiles[gFileCount];
        copy(f.path, sizeof(f.path), dir);
        if (f.path[std::strlen(f.path) - 1] != '/') append(f.path, sizeof(f.path), "/");
        const std::size_t at = std::strlen(f.path);
        append(f.path, sizeof(f.path), names[i].name);
        if (std::strlen(f.path) != at + std::strlen(names[i].name)) continue;   // too long
        f.name = f.path + at;
        f.folder = names[i].folder;
        std::Stat st = {};
        f.mtime = std::stat(f.path, &st) != fail ? st.st_mtime : 0;
        ++gFileCount;
        if (f.folder && depth < 3) walk(f.path, depth + 1);
    }
    delete[] names;
}

void walk_home() {
    if (gFilesWalked) return;
    gFilesWalked = true;
    if (!gFiles) gFiles = new FileEntry[kMaxFiles];
    gFileCount = 0;
    if (gFiles) walk(home_dir(), 1);
}

// ---- search -------------------------------------------------------------------

const char* result_name(const Result& r) {
    switch (r.kind) {
    case ResultKind::App: return gApps[r.app].name;
    case ResultKind::File:
    case ResultKind::Folder: return gFiles[r.file].name;
    default: return gQuery;
    }
}

bool command_exists(const char* word) {
    if (!word[0]) return false;
    const char* const dirs[] = { "/bin/", "/usr/bin/", "/usr/local/bin/" };
    for (const char* d : dirs) {
        char path[192] = {};
        copy(path, sizeof(path), d);
        append(path, sizeof(path), word);
        std::Stat st = {};
        if (std::stat(path, &st) != fail && (st.st_mode & 0170000) == 0100000) return true;
    }
    return false;
}

// The query's first word, when it names a program on the PATH.
bool looks_like_command(const char* query) {
    char word[64] = {};
    std::size_t n = 0;
    while (query[n] && query[n] != ' ' && n + 1 < sizeof(word)) {
        word[n] = query[n];
        ++n;
    }
    word[n] = '\0';
    return command_exists(word);
}

void add_result(const Result& r) {
    if (gResultCount < kMaxResults) gResults[gResultCount++] = r;
}

void search() {
    gResultCount = 0;
    gSelected = 0;
    gInActions = false;
    gAction = 0;
    const char* q = gQuery;
    while (*q == ' ') ++q;
    if (*q == '>') {
        // A command for a new Terminal.
        Result r = {};
        r.kind = ResultKind::Command;
        add_result(r);
        changed();
        return;
    }
    char needle[128] = {};
    std::size_t n = 0;
    for (; q[n] && n + 1 < sizeof(needle); ++n) needle[n] = lower(q[n]);
    while (n > 0 && needle[n - 1] == ' ') needle[--n] = '\0';
    if (n == 0) {
        changed();
        return;
    }

    // Apps: the start of a word of the name > anywhere in it > a keyword >
    // the description.
    Result apps[kMaxApps];
    int appCount = 0;
    for (int i = 0; i < gAppCount; ++i) {
        const int a = gOrder[i];
        Result r = {};
        r.kind = ResultKind::App;
        r.app = a;
        r.matchAt = find_ci(gApps[a].name, needle);
        r.matchLength = static_cast<int>(n);
        if (r.matchAt >= 0) {
            r.score = r.matchAt == 0 ? 100 : word_start(gApps[a].name, r.matchAt) ? 90 : 70;
        } else if (find_ci(gApps[a].keywords, needle) >= 0 || find_ci(gApps[a].note, needle) >= 0) {
            r.score = 60;
        } else if (n >= 3 && find_ci(gApps[a].description, needle) >= 0) {
            r.score = 40;
        } else {
            continue;
        }
        apps[appCount++] = r;
    }
    // Files: the name's start > a word in it > anywhere; newer first.
    walk_home();
    Result files[kMaxResults];
    int fileCount = 0;
    for (int f = 0; f < gFileCount; ++f) {
        const int at = find_ci(gFiles[f].name, needle);
        if (at < 0) continue;
        Result r = {};
        r.kind = gFiles[f].folder ? ResultKind::Folder : ResultKind::File;
        r.file = f;
        r.matchAt = at;
        r.matchLength = static_cast<int>(n);
        r.score = at == 0 ? 80 : word_start(gFiles[f].name, at) ? 65 : 45;
        // Kept: the best kMaxResults, ties going to the newer.
        int slot = fileCount < kMaxResults ? fileCount++ : -1;
        if (slot < 0) {
            int worst = 0;
            for (int k = 1; k < kMaxResults; ++k) {
                const Result& w = files[k];
                const Result& b = files[worst];
                if (w.score < b.score || (w.score == b.score && gFiles[w.file].mtime < gFiles[b.file].mtime)) worst = k;
            }
            const Result& w = files[worst];
            if (r.score < w.score || (r.score == w.score && gFiles[f].mtime <= gFiles[w.file].mtime)) continue;
            slot = worst;
        }
        files[slot] = r;
    }
    auto better = [](const Result& a, const Result& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.kind == ResultKind::App || b.kind == ResultKind::App) return false;
        return gFiles[a.file].mtime > gFiles[b.file].mtime;
    };
    for (int i = 1; i < appCount; ++i) {
        const Result v = apps[i];
        int j = i;
        while (j > 0 && better(v, apps[j - 1])) { apps[j] = apps[j - 1]; --j; }
        apps[j] = v;
    }
    for (int i = 1; i < fileCount; ++i) {
        const Result v = files[i];
        int j = i;
        while (j > 0 && better(v, files[j - 1])) { files[j] = files[j - 1]; --j; }
        files[j] = v;
    }
    // Settings: the start of a word of the title > anywhere in it > a word.
    Result settings[kMaxResults];
    int settingCount = 0;
    for (int i = 0; i < kSettingCount && settingCount < kMaxResults; ++i) {
        Result r = {};
        r.kind = ResultKind::Setting;
        r.setting = i;
        r.matchAt = find_ci(kSettings[i].title, needle);
        r.matchLength = static_cast<int>(n);
        if (r.matchAt >= 0) {
            r.score = r.matchAt == 0 ? 75 : word_start(kSettings[i].title, r.matchAt) ? 65 : 50;
        } else if (n >= 3 && find_ci(kSettings[i].words, needle) >= 0) {
            r.score = 40;
        } else {
            continue;
        }
        int j = settingCount++;
        while (j > 0 && settings[j - 1].score < r.score) { settings[j] = settings[j - 1]; --j; }
        settings[j] = r;
    }
    // Best match first (the best of all), then the groups (Figma 04):
    // apps, settings, files (3 each), then the web.
    int ai = 0, si = 0, fi = 0;
    const int bestApp = appCount ? apps[0].score : -1;
    const int bestSetting = settingCount ? settings[0].score : -1;
    const int bestFile = fileCount ? files[0].score : -1;
    if (bestApp >= 0 && bestApp >= bestSetting && bestApp >= bestFile) add_result(apps[ai++]);
    else if (bestSetting >= 0 && bestSetting >= bestFile) add_result(settings[si++]);
    else if (bestFile >= 0) add_result(files[fi++]);
    for (int k = 0; ai < appCount && k < 3; ++k) add_result(apps[ai++]);
    for (int k = 0; si < settingCount && k < 3; ++k) add_result(settings[si++]);
    for (int k = 0; fi < fileCount && k < 3; ++k) add_result(files[fi++]);
    if (gResultCount > 0 && (app_named("Ladybird") >= 0 || app_named("Browser") >= 0)) {
        Result r = {};
        r.kind = ResultKind::Web;
        add_result(r);
    }
    if (gResultCount == 0) {
        Result r = {};
        r.kind = ResultKind::SearchFiles;
        add_result(r);
        if (looks_like_command(gQuery)) {
            r.kind = ResultKind::RunInTerminal;
            add_result(r);
        }
    }
    changed();
}

// The group a result belongs to, for its heading.
const char* group_of(int index) {
    if (index == 0) return gResults[0].kind == ResultKind::Command ? "Command" : "Best match";
    switch (gResults[index].kind) {
    case ResultKind::App: return "Apps";
    case ResultKind::Setting: return "Settings";
    case ResultKind::File:
    case ResultKind::Folder: return "Files";
    case ResultKind::Web: return "Web";
    default: return "";
    }
}

// ---- actions ------------------------------------------------------------------

void close_menu();

bool spawn_with(const char* program, const char* argument) {
    const char* const argv[] = { program, argument, nullptr };
    const char* const plain[] = { program, nullptr };
    return spawn_in_session(program, argument ? argv : plain);
}

bool launch_app(int a) {
    if (a < 0 || a >= gAppCount) return false;
    close_menu();
    // Settings is one window: a second launch brings it forward.
    const bool ok = std::strcmp(gApps[a].name, "Settings") == 0 ? launch_settings(nullptr)
                                                                : spawn_with(gApps[a].launch, nullptr);
    write_str(ok ? "[graphics.compositor] start: launched " : "[graphics.compositor] start: could not start ");
    write_str(gApps[a].name);
    write_str("\n");
    return ok;
}

// Files at `path` (a folder, or a file to select in its folder).
void open_in_files(const char* path) {
    const int a = app_named("Files");
    close_menu();
    write_str("[graphics.compositor] start: showing ");
    write_str(path);
    write_str(" in Files\n");
    if (a >= 0) spawn_with(gApps[a].launch, path);
}

bool text_like(const char* name) {
    const char* dot = last_of(name, '.');
    if (!dot) return true;   // README, Makefile
    const char* const kinds[] = { ".txt", ".md", ".c", ".h", ".cpp", ".hpp", ".cc", ".sh", ".py", ".json",
                                  ".log", ".cfg", ".conf", ".ini", ".js", ".ts", ".rs", ".go", ".java",
                                  ".lua", ".html", ".css", ".xml", ".yml", ".yaml", ".toml", ".mk", ".s",
                                  ".asm", ".csv", nullptr };
    for (int i = 0; kinds[i]; ++i) {
        if (compare_names(dot, kinds[i]) == 0) return true;
    }
    return false;
}

void open_file(const FileEntry& f) {
    if (f.folder) {
        open_in_files(f.path);
        return;
    }
    char recentKey[96];
    user_key(recentKey, sizeof(recentKey), "recent.files");
    is_push(recentKey, f.path, 20);
#ifdef ZANDEX_HOSTED
    // The program the host system opens such files with.
    close_menu();
    spawn_with("/Apps/Files/open", f.path);
    return;
#endif
    // Text with Notepad, the rest shown in its folder.
    const int notepad = app_named("Notepad");
    if (notepad >= 0 && text_like(f.name)) {
        close_menu();
        write_str("[graphics.compositor] start: opening ");
        write_str(f.path);
        write_str(" with Notepad\n");
        spawn_with(gApps[notepad].launch, f.path);
        return;
    }
    open_in_files(f.path);
}

// A recent file: opened as a search result would be.
void open_path(const char* path) {
    static FileEntry f;
    copy(f.path, sizeof(f.path), path);
    const char* slash = last_of(f.path, '/');
    f.name = slash ? slash + 1 : f.path;
    f.folder = is_dir(path);
    open_file(f);
}

void run_in_terminal(const char* command) {
    const int a = app_named("Terminal");
    close_menu();
    if (a < 0) return;
    write_str("[graphics.compositor] start: running a command in Terminal\n");
    const char* const argv[] = { gApps[a].launch, "-c", command, nullptr };
    spawn_in_session(gApps[a].launch, argv);
}

int action_count(const Result& r) {
    switch (r.kind) {
    case ResultKind::App: return 3;      // Open, Open new window, Open file location
    case ResultKind::File: return 3;     // Open, Open file location, Copy path
    case ResultKind::Folder: return 2;   // Open, Copy path
    default: return 1;
    }
}

Action action_at(const Result& r, int i) {
    switch (r.kind) {
    case ResultKind::App: return i == 0 ? Action::Open : i == 1 ? Action::OpenNew : Action::OpenLocation;
    case ResultKind::Setting:
    case ResultKind::Web: return Action::Open;
    case ResultKind::File: return i == 0 ? Action::Open : i == 1 ? Action::OpenLocation : Action::CopyPath;
    case ResultKind::Folder: return i == 0 ? Action::Open : Action::CopyPath;
    default: return Action::Run;
    }
}

const char* action_label(const Result& r, Action action) {
    switch (action) {
    case Action::Open: return "Open";
    case Action::OpenNew: return "Open new window";
    case Action::OpenLocation: return "Open file location";
    case Action::CopyPath: return "Copy path";
    case Action::Run:
        return r.kind == ResultKind::SearchFiles ? "Search in Files" : "Run in Terminal";
    }
    return "";
}

void act(const Result& r, Action action) {
    switch (r.kind) {
    case ResultKind::App:
        if (action == Action::Open) {
            // Its window when it has one, else it starts.
            std::WindowInfo windows[64];
            const std::uint64_t count = fetch_windows(windows, 64);
            for (std::uint64_t i = 0; i < count; ++i) {
                if ((windows[i].state & std::WindowStateClosed) == 0 && gApps[r.app].window[0] &&
                    std::strcmp(windows[i].title, gApps[r.app].window) == 0) {
                    close_menu();
                    std::compositor_focus_window(windows[i].id);
                    return;
                }
            }
            launch_app(r.app);
        } else if (action == Action::OpenNew) {
            launch_app(r.app);
        } else {
            open_in_files(gApps[r.app].dir);
        }
        return;
    case ResultKind::Setting:
        close_menu();
        launch_settings(kSettings[r.setting].page);
        return;
    case ResultKind::Web: {
        // The browser with a search for the query.
        char url[sizeof(gQuery) * 3 + 40] = "https://duckduckgo.com/?q=";
        std::size_t n = std::strlen(url);
        for (const char* q = gQuery; *q && n + 4 < sizeof(url); ++q) {
            const unsigned char ch = static_cast<unsigned char>(*q);
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.') {
                url[n++] = static_cast<char>(ch);
            } else if (ch == ' ') {
                url[n++] = '+';
            } else {
                static const char kHex[] = "0123456789ABCDEF";
                url[n++] = '%';
                url[n++] = kHex[ch >> 4];
                url[n++] = kHex[ch & 15];
            }
        }
        url[n] = '\0';
        int a = app_named("Ladybird");
        if (a < 0) a = app_named("Browser");
        close_menu();
        if (a >= 0) spawn_with(gApps[a].launch, url);
        return;
    }
    case ResultKind::File:
    case ResultKind::Folder: {
        const FileEntry& f = gFiles[r.file];
        if (action == Action::Open) {
            open_file(f);
        } else if (action == Action::OpenLocation) {
            open_in_files(f.path);
        } else {
            ic_set_text(f.path, std::strlen(f.path));
            close_menu();
        }
        return;
    }
    case ResultKind::Command: {
        const char* command = gQuery;
        while (*command == ' ' || *command == '>') ++command;
        if (*command) run_in_terminal(command);
        return;
    }
    case ResultKind::RunInTerminal:
        run_in_terminal(gQuery);
        return;
    case ResultKind::SearchFiles:
        open_in_files(home_dir());
        return;
    }
}

void power(int what) {
    // 1 restart, 2 shut down, 3 sign out.
    if (what != 3 && live_system() && !gConfirmLive) {
        gConfirmLive = true;
        gConfirmAction = what;
        changed();
        return;
    }
    close_menu();
    if (what == 3) {
        // With accounts: the session ends and the sign-in comes back.
        if (greeter_enabled() && session_account()) {
            session_sign_out();
            return;
        }
        // Without (a test image's compositor): every app closes; the desktop stays.
        std::WindowInfo windows[64];
        const std::uint64_t count = fetch_windows(windows, 64);
        for (std::uint64_t i = 0; i < count; ++i) {
            std::compositor_control_window(windows[i].id, std::WindowControlAction::Close);
        }
        write_str("[graphics.compositor] start: signed out (apps closed)\n");
        return;
    }
    write_str(what == 1 ? "[graphics.compositor] start: restart\n" : "[graphics.compositor] start: shut down\n");
    system_power(what == 1);
}

// The root is not a disk (the live system): what is changed is lost.
bool live_system() {
    static char mtab[2048];
    if (ui::read_small_file("/etc/mtab", mtab, sizeof(mtab)) < 0) return true;
    return find_ci(mtab, "/dev/root / ") < 0;
}

// ---- open, close -------------------------------------------------------------

void grab(bool on) {
    std::compositor_control_window(0, on ? std::WindowControlAction::GrabKeyboard
                                         : std::WindowControlAction::ReleaseKeyboard);
}

void reset_view() {
    gView = View::Main;
    gFocus = Focus::Search;
    gPinnedFocus = 0;
    gFocusVisible = false;
    gQuery[0] = '\0';
    gQueryLength = 0;
    gResultCount = 0;
    gListTop = 0;
    gListFocus = 0;
    gPowerOpen = gAccountOpen = gConfirmLive = false;
    gMenuOpen = false;
    gHover = -1;
    gInActions = false;
}

void open_menu() {
    load_icons();
    load_catalog();
    reset_view();
    gFilesWalked = false;   // the home folder may have changed since
    gStartOpen = true;
    grab(true);
    changed();
    write_str("[graphics.compositor] start: opened, ");
    write_u64(static_cast<std::uint64_t>(gAppCount));
    write_str(" apps, ");
    write_u64(static_cast<std::uint64_t>(gRecentCount));
    write_str(" recent, pinned:");
    for (int i = 0; i < gPinnedCount; ++i) {
        write_str(i ? "," : " ");
        write_str(gApps[gPinned[i]].name);
    }
    write_str("\n");
}

void close_menu() {
    if (!gStartOpen) return;
    gStartOpen = false;
    grab(false);
    changed();
    write_str("[graphics.compositor] start: closed\n");
}

// ---- layout -------------------------------------------------------------------

// The panel as Figma "03 Launcher" draws it (680 wide, a 1 px border, its
// content 20 px inside that): the search field, Pinned (cells of 100 x 96
// spread over the width, 8 apart), Recent (rows of 44) and the footer (60).
constexpr int kInset = 21;          // the border and the content's padding
constexpr int kCellW = 100, kCellRowH = 96, kCellGap = 8;
constexpr int kFooterH = 60;
int pinned_columns(int width) { return width < 520 ? 3 : width < 660 ? 4 : 6; }
// Recent shows the newest three as rows (Zandex design).
int recent_count() { return gRecentCount < 3 ? gRecentCount : 3; }
bool recent_shown() { return gRecentCount > 0; }
// Pinned's rows: as many as the pins need, one for the hint when none, at
// most three.
int pinned_rows(int width) {
    const int cols = pinned_columns(width);
    const int rows = (gPinnedCount + cols - 1) / cols;
    return rows < 1 ? 1 : rows > 3 ? 3 : rows;
}
int grid_height(int rows) { return rows * kCellRowH + (rows - 1) * kCellGap; }
// The main page's height: search, Pinned, Recent and the footer, so the
// panel is as tall as what it shows. Search and All apps get more room for
// lists.
int main_height(int width) {
    int h = kInset + 44 + 20 + 28 + 20 + grid_height(pinned_rows(width)) + 20;
    if (recent_shown()) h += 28 + 20 + recent_count() * 44 + 20;
    return h + kFooterH + 1;
}

int search_height();

Rect card_rect(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH) {
    // 8 above the taskbar and from the screen's left edge.
    const int bottom = layout.bar.height > 0 ? layout.bar.y - 8 : static_cast<int>(screenH) - 8;
    int width = kWidth < static_cast<int>(screenW) - 16 ? kWidth : static_cast<int>(screenW) - 16;
    int wanted = gView == View::Search ? search_height() : main_height(width);
    if (gView == View::AllApps && wanted < kHeight) wanted = kHeight;
    const int height = wanted < bottom - 8 ? wanted : bottom - 8;
    const int x = 8;
    return { x, bottom - height, width, height };
}

Rect search_box(const Rect& c) { return { c.x + kInset, c.y + kInset, c.width - 2 * kInset, 44 }; }
int header_y(const Rect& c) { return c.y + kInset + 44 + 20; }
Rect all_apps_button(const Rect& c) { return { c.right() - kInset - 86, header_y(c), 86, 28 }; }
Rect back_button(const Rect& c) { return { c.x + kInset, header_y(c), 80, 28 }; }
int pinned_columns(const Rect& c) { return pinned_columns(c.width); }
int grid_top(const Rect& c) { return header_y(c) + 28 + 20; }
Rect pinned_cell(const Rect& c, int i) {
    const int cols = pinned_columns(c);
    const int span = c.width - 2 * kInset - kCellW;
    const int col = i % cols;
    const int x = c.x + kInset + (cols > 1 ? (span * col + (cols - 1) / 2) / (cols - 1) : span / 2);
    return { x, grid_top(c) + (i / cols) * (kCellRowH + kCellGap), kCellW, kCellRowH };
}
int pinned_visible(const Rect& c) {
    int rows = pinned_rows(c.width);
    const int fit = (c.height - kFooterH - (grid_top(c) - c.y)) / (kCellRowH + kCellGap);   // a short screen
    if (rows > fit) rows = fit < 1 ? 1 : fit;
    const int max = rows * pinned_columns(c);
    return gPinnedCount < max ? gPinnedCount : max;
}
// Recent: its heading 20 under Pinned, then a row of 44 per file.
int recent_heading_y(const Rect& c) {
    const int cols = pinned_columns(c);
    const int rows = (pinned_visible(c) + cols - 1) / cols;
    return grid_top(c) + grid_height(rows < 1 ? 1 : rows) + 20;
}
Rect more_button(const Rect& c) { return { c.right() - kInset - 68, recent_heading_y(c), 68, 28 }; }
Rect recent_rect(const Rect& c, int i) { return { c.x + kInset, recent_heading_y(c) + 48 + i * 44, c.width - 2 * kInset, 44 }; }
Rect footer(const Rect& c) { return { c.x + 1, c.bottom() - 1 - kFooterH, c.width - 2, kFooterH }; }
Rect account_rect(const Rect& c) { const Rect f = footer(c); return { f.x + 12, f.y + 8, 240, 44 }; }
// The footer's buttons, right to left: power, lock (when the session can be
// locked), settings (Zandex design).
bool can_lock() { return greeter_enabled() && session_account() != nullptr; }
Rect power_button(const Rect& c) { return { c.right() - 49, footer(c).y + 13, 36, 36 }; }
Rect lock_button(const Rect& c) { return { c.right() - 97, footer(c).y + 13, 36, 36 }; }
Rect settings_button(const Rect& c) { return { c.right() - (can_lock() ? 145 : 97), footer(c).y + 13, 36, 36 }; }
Rect power_menu(const Rect& c) { return { c.right() - 244, footer(c).y - 8 - 132, 220, 132 }; }
Rect power_item(const Rect& c, int i) { const Rect m = power_menu(c); return { m.x + 6, m.y + 6 + i * 40, m.width - 12, 40 }; }
enum class AccountItem { Settings, Lock, Switch, SignOut };
int account_items(AccountItem* out) {
    int n = 0;
    if (gHasSettings) out[n++] = AccountItem::Settings;
    if (greeter_enabled() && session_account()) {
        out[n++] = AccountItem::Lock;
        out[n++] = AccountItem::Switch;
    }
    out[n++] = AccountItem::SignOut;
    return n;
}
int account_item_count() {
    AccountItem items[4];
    return account_items(items);
}
Rect account_menu(const Rect& c) {
    const int h = 12 + account_item_count() * 40;
    return { c.x + 16, footer(c).y - 8 - h, 240, h };
}
Rect account_item(const Rect& c, int i) { const Rect m = account_menu(c); return { m.x + 6, m.y + 6 + i * 40, m.width - 12, 40 }; }
Rect menu_rect(const Rect& c) { return { c.x + gMenuX, c.y + gMenuY, 200, 12 + gMenuCount * 40 }; }
Rect menu_item(const Rect& c, int i) { const Rect m = menu_rect(c); return { m.x + 6, m.y + 6 + i * 40, m.width - 12, 40 }; }
Rect confirm_rect(const Rect& c) { return { c.x + 60, c.y + (c.height - 180) / 2, c.width - 120, 180 }; }
Rect confirm_ok(const Rect& c) { const Rect m = confirm_rect(c); return { m.right() - 16 - 104, m.bottom() - 16 - 36, 104, 36 }; }
Rect confirm_cancel(const Rect& c) { const Rect ok = confirm_ok(c); return { ok.x - 8 - 92, ok.y, 92, 36 }; }
int list_rows(const Rect& c) { return (c.height - kFooterH - 1 - kListTop) / kListRow; }
Rect list_row(const Rect& c, int visibleIndex) { return { c.x + 52, c.y + kListTop + 4 + visibleIndex * kListRow, c.width - 68, 40 }; }

// Search (Figma 04): the best match as a 92 px card 16 under the field,
// then each group: its heading (16) 16 under what came before, its rows of
// 44 from 18 under the heading, 2 apart.
int result_y(int index) {
    int y = kInset + 44 + 16;
    if (index == 0) return y;
    y += 92;
    for (int i = 1; i <= index; ++i) {
        if (std::strcmp(group_of(i), group_of(i - 1)) != 0 || i == 1) y += 16 + 18;
        if (i == index) return y;
        y += 44 + 2;
    }
    return y;
}
// The group heading over row `index` (its first), or -1.
int heading_y(int index) {
    if (index < 1) return -1;
    if (index == 1 || std::strcmp(group_of(index), group_of(index - 1)) != 0) return result_y(index) - 18;
    return -1;
}
Rect result_rect(const Rect& c, int index) {
    return { c.x + kInset, c.y + result_y(index), c.width - 2 * kInset, index == 0 ? 92 : 44 };
}
// The selected result's actions: the best match's two buttons in its card;
// a row's (Tab) on its right.
Rect action_rect(const Rect& c, int i) {
    const ui::Theme& t = ui::theme();
    const Result& r = gResults[gSelected];
    const Rect row = result_rect(c, gSelected);
    if (gSelected == 0) {
        int x = row.x + 407;
        for (int k = 0; k < i; ++k) x += t.fontMedium().width(action_label(r, action_at(r, k))) + 24 + 16;
        const int w = t.fontMedium().width(action_label(r, action_at(r, i))) + 24;
        return { x, row.y + 30, w, 32 };
    }
    int x = row.right() - 8;
    Rect out = {};
    for (int k = action_count(r) - 1; k >= i; --k) {
        const int w = t.fontMedium().width(action_label(r, action_at(r, k))) + 20;
        x -= w;
        out = { x, row.y + 8, w, 28 };
        x -= 8;
    }
    return out;
}
// The search view's height: what it shows, then 20, then the key hints.
int search_height() {
    if (gResultCount == 0) return kHeight;
    return result_y(gResultCount - 1) + (gResultCount == 1 ? 92 : 44) + 20 + 45 + 1;
}

// Hit codes for the pointer.
enum Hit {
    HitNone = -1,
    HitSearch = 1000, HitAllApps, HitBack, HitAccount, HitLock, HitSettings, HitPower, HitMore,
    HitPowerItem = 1100,   // + i
    HitAccountItem = 1200, // + i
    HitConfirmOk = 1300, HitConfirmCancel,
    HitPinned = 2000,      // + i
    HitList = 3000,        // + app order index
    HitResult = 4000,      // + i
    HitAction = 5000,      // + i
    HitRecent = 6000,      // + i
    HitMenuItem = 7000,    // + i
    HitCard = 9000,
};

int hit_test(const Rect& c, int x, int y) {
    if (gConfirmLive) {
        if (confirm_ok(c).contains(x, y)) return HitConfirmOk;
        if (confirm_cancel(c).contains(x, y)) return HitConfirmCancel;
        return c.contains(x, y) ? HitCard : HitNone;
    }
    if (gPowerOpen) {
        for (int i = 0; i < 3; ++i) {
            if (power_item(c, i).contains(x, y)) return HitPowerItem + i;
        }
    }
    if (gAccountOpen) {
        for (int i = 0; i < account_item_count(); ++i) {
            if (account_item(c, i).contains(x, y)) return HitAccountItem + i;
        }
    }
    if (gMenuOpen) {
        for (int i = 0; i < gMenuCount; ++i) {
            if (menu_item(c, i).contains(x, y)) return HitMenuItem + i;
        }
    }
    if (!c.contains(x, y)) return HitNone;
    if (search_box(c).contains(x, y)) return HitSearch;
    // The footer (searching, it is the key hints: nothing to press).
    if (gView != View::Search) {
        if (account_rect(c).contains(x, y)) return HitAccount;
        if (power_button(c).contains(x, y)) return HitPower;
        if (gHasSettings && settings_button(c).contains(x, y)) return HitSettings;
        if (can_lock() && lock_button(c).contains(x, y)) return HitLock;
    }
    if (gView == View::Main) {
        if (all_apps_button(c).contains(x, y)) return HitAllApps;
        if (recent_shown() && more_button(c).contains(x, y)) return HitMore;
        for (int i = 0; i < pinned_visible(c); ++i) {
            if (pinned_cell(c, i).contains(x, y)) return HitPinned + i;
        }
        for (int i = 0; i < recent_count(); ++i) {
            if (recent_rect(c, i).contains(x, y)) return HitRecent + i;
        }
    } else if (gView == View::AllApps) {
        if (back_button(c).contains(x, y)) return HitBack;
        for (int v = 0; v < list_rows(c); ++v) {
            const int i = gListTop + v;
            if (i < gAppCount && list_row(c, v).contains(x, y)) return HitList + i;
        }
    } else {
        // The selected one's buttons first (they are inside its rect).
        if (gResultCount && (gSelected == 0 || gInActions)) {
            const int n = gSelected == 0 ? (action_count(gResults[0]) < 2 ? action_count(gResults[0]) : 2)
                                         : action_count(gResults[gSelected]);
            for (int i = 0; i < n; ++i) {
                if (action_rect(c, i).contains(x, y)) return HitAction + i;
            }
        }
        for (int i = 0; i < gResultCount; ++i) {
            if (result_rect(c, i).contains(x, y)) return HitResult + i;
        }
    }
    return HitCard;
}

bool pinned(int app) {
    for (int i = 0; i < gPinnedCount; ++i) {
        if (gPinned[i] == app) return true;
    }
    return false;
}

void menu_action(MenuAction action) {
    const int a = gMenuApp;
    gMenuOpen = false;
    if (a < 0 || a >= gAppCount) return;
    if (action == MenuAction::Pin && !pinned(a) && gPinnedCount < kMaxPinned) {
        gPinned[gPinnedCount++] = a;
        write_str("[graphics.compositor] start: pinned ");
    } else if (action == MenuAction::Unpin || action == MenuAction::Front) {
        int at = -1;
        for (int i = 0; i < gPinnedCount; ++i) {
            if (gPinned[i] == a) at = i;
        }
        if (at < 0) return;
        for (int i = at; i + 1 < gPinnedCount; ++i) gPinned[i] = gPinned[i + 1];
        --gPinnedCount;
        if (action == MenuAction::Front) {
            for (int i = gPinnedCount; i > 0; --i) gPinned[i] = gPinned[i - 1];
            gPinned[0] = a;
            ++gPinnedCount;
            write_str("[graphics.compositor] start: moved to the front ");
        } else {
            write_str("[graphics.compositor] start: unpinned ");
        }
    } else {
        return;
    }
    write_str(gApps[a].name);
    write_str("\n");
    save_pins();
}

// The right-click menu for app `a`, at (x, y) on the screen.
void open_app_menu(const Rect& c, int a, int x, int y, bool inPinned) {
    gMenuApp = a;
    gMenuCount = 0;
    if (pinned(a)) {
        gMenuActions[gMenuCount++] = MenuAction::Unpin;
        if (inPinned && gPinnedCount > 1 && gPinned[0] != a) gMenuActions[gMenuCount++] = MenuAction::Front;
    } else {
        gMenuActions[gMenuCount++] = MenuAction::Pin;
    }
    const int w = 200, h = 12 + gMenuCount * 40;
    int mx = x - c.x, my = y - c.y;
    if (mx + w > c.width - 8) mx = c.width - 8 - w;
    if (my + h > c.height - 8) my = c.height - 8 - h;
    gMenuX = mx < 8 ? 8 : mx;
    gMenuY = my < 8 ? 8 : my;
    gMenuOpen = true;
    gPowerOpen = gAccountOpen = false;
}

void activate(int hit, const Rect& c) {
    (void)c;
    if (hit >= HitMenuItem && hit < HitMenuItem + 3) {
        menu_action(gMenuActions[hit - HitMenuItem]);
        changed();
        return;
    }
    if (hit >= HitRecent && hit < HitRecent + kMaxRecent) {
        open_path(gRecent[hit - HitRecent]);
        changed();
        return;
    }
    if (hit >= HitPinned && hit < HitPinned + kMaxPinned) {
        launch_app(gPinned[hit - HitPinned]);
    } else if (hit >= HitList && hit < HitList + kMaxApps) {
        launch_app(gOrder[hit - HitList]);
    } else if (hit >= HitResult && hit < HitResult + kMaxResults) {
        const Result& r = gResults[hit - HitResult];
        act(r, action_at(r, 0));
    } else if (hit >= HitAction && hit < HitAction + 8) {
        const Result& r = gResults[gSelected];
        act(r, action_at(r, hit - HitAction));
    } else if (hit >= HitPowerItem && hit < HitPowerItem + 3) {
        const int item = hit - HitPowerItem;
        power(item == 0 ? 3 : item == 1 ? 1 : 2);
    } else if (hit >= HitAccountItem && hit < HitAccountItem + 4) {
        AccountItem items[4];
        const int n = account_items(items);
        const int item = hit - HitAccountItem;
        if (item < n) {
            switch (items[item]) {
            case AccountItem::Settings:
                close_menu();
                launch_settings("your-info");
                break;
            case AccountItem::Lock:
                close_menu();
                session_lock();
                break;
            case AccountItem::Switch:
                close_menu();
                session_switch_user();
                break;
            case AccountItem::SignOut:
                power(3);
                break;
            }
        }
    } else if (hit == HitConfirmOk) {
        const int what = gConfirmAction;
        gConfirmLive = false;
        close_menu();
        system_power(what == 1);
    } else if (hit == HitConfirmCancel) {
        gConfirmLive = false;
        gPowerOpen = false;
    } else if (hit == HitAllApps) {
        gView = View::AllApps;
        gListTop = gListFocus = 0;
    } else if (hit == HitBack) {
        gView = View::Main;
    } else if (hit == HitMore) {
        open_in_files(home_dir());
    } else if (hit == HitPower) {
        // The power dialog (Figma 10), over the desktop.
        close_menu();
        power_dialog_open();
    } else if (hit == HitAccount) {
        gAccountOpen = !gAccountOpen;
        gPowerOpen = false;
    } else if (hit == HitLock) {
        close_menu();
        session_lock();
    } else if (hit == HitSettings) {
        close_menu();
        launch_settings(nullptr);
    }
    changed();
}

// ---- keys -----------------------------------------------------------------------

bool gSuperDown = false;
bool gSuperAlone = false;
}  // namespace

// Super was part of a shortcut taken elsewhere (Super+Left ...): its release
// is not a tap.
void start_super_used() { gSuperAlone = false; }

namespace {

void set_query(const char* text, std::size_t length) {
    if (length >= sizeof(gQuery)) length = sizeof(gQuery) - 1;
    std::memcpy(gQuery, text, length);
    gQuery[length] = '\0';
    gQueryLength = length;
    gPowerOpen = gAccountOpen = false;
    if (gQueryLength == 0) {
        gView = View::Main;
        gResultCount = 0;
    } else {
        gView = View::Search;
        search();
    }
    gFocus = Focus::Search;
}

void type_text(const char* text) {
    char next[sizeof(gQuery)];
    copy(next, sizeof(next), gQuery);
    append(next, sizeof(next), text);
    set_query(next, std::strlen(next));
}

void backspace(bool word) {
    std::size_t n = gQueryLength;
    if (n == 0) {
        if (gView == View::AllApps) gView = View::Main;
        return;
    }
    if (word) {
        while (n > 0 && gQuery[n - 1] == ' ') --n;
        while (n > 0 && gQuery[n - 1] != ' ') --n;
    } else {
        --n;
        while (n > 0 && (static_cast<unsigned char>(gQuery[n]) & 0xC0) == 0x80) --n;
    }
    set_query(gQuery, n);
}

// Esc goes back one level (spec §2).
void escape() {
    if (gMenuOpen) {
        gMenuOpen = false;
    } else if (gConfirmLive) {
        gConfirmLive = false;
        gPowerOpen = false;
    } else if (gPowerOpen || gAccountOpen) {
        gPowerOpen = gAccountOpen = false;
    } else if (gQueryLength) {
        set_query("", 0);
    } else if (gView == View::AllApps) {
        gView = View::Main;
    } else {
        close_menu();
    }
}

void keep_list_visible(const Rect& c) {
    const int rows = list_rows(c);
    if (gListFocus < gListTop) gListTop = gListFocus;
    if (gListFocus >= gListTop + rows) gListTop = gListFocus - rows + 1;
}

// All apps: a letter jumps to the first app with it (a second letter soon
// after refines it); later ones start a search.
bool jump_letter(const char* text, const Rect& c) {
    if (!text[0] || text[1] || text[0] == ' ') return false;
    const std::uint64_t now = std::gettime();
    std::size_t n = std::strlen(gJump);
    if (now - gJumpMs > 600 || n + 1 >= sizeof(gJump)) {
        n = 0;
    }
    gJump[n] = lower(text[0]);
    gJump[n + 1] = '\0';
    gJumpMs = now;
    for (int i = 0; i < gAppCount; ++i) {
        const char* name = gApps[gOrder[i]].name;
        std::size_t k = 0;
        while (gJump[k] && lower(name[k]) == gJump[k]) ++k;
        if (!gJump[k]) {
            gListFocus = i;
            gFocusVisible = true;
            keep_list_visible(c);
            return true;
        }
    }
    return n > 0 ? false : true;   // an unknown first letter does nothing; a second one starts a search
}

void main_key(std::uint16_t key, bool shift, const Rect& c) {
    const int count = pinned_visible(c);
    const int cols = pinned_columns(c);
    gFocusVisible = true;
    if (key == std::KeyTab) {
        // search -> Pinned -> All apps -> footer, and back.
        Focus order[8];
        int n = 0;
        order[n++] = Focus::Search;
        if (count) order[n++] = Focus::Pinned;
        order[n++] = Focus::AllAppsButton;
        order[n++] = Focus::Account;
        if (gHasSettings) order[n++] = Focus::SettingsButton;
        if (can_lock()) order[n++] = Focus::LockButton;
        order[n++] = Focus::Power;
        int at = 0;
        for (int i = 0; i < n; ++i) {
            if (order[i] == gFocus) at = i;
        }
        gFocus = order[(at + (shift ? n - 1 : 1)) % n];
        return;
    }
    if (gFocus == Focus::Search) {
        if (key == std::KeyDown && count) {
            gFocus = Focus::Pinned;
            gPinnedFocus = 0;
        } else if (key == std::KeyRight && gQueryLength == 0) {
            gFocus = Focus::AllAppsButton;
        }
        return;
    }
    if (gFocus == Focus::Pinned) {
        if (key == std::KeyLeft && gPinnedFocus > 0) --gPinnedFocus;
        if (key == std::KeyRight && gPinnedFocus + 1 < count) ++gPinnedFocus;
        if (key == std::KeyUp) {
            if (gPinnedFocus >= cols) gPinnedFocus -= cols;
            else gFocus = Focus::Search;
        }
        if (key == std::KeyDown) {
            if (gPinnedFocus + cols < count) gPinnedFocus += cols;
            else gFocus = Focus::Account;
        }
        if (key == std::KeyEnter || key == std::KeypadEnter) launch_app(gPinned[gPinnedFocus]);
        return;
    }
    if (key == std::KeyEnter || key == std::KeypadEnter || key == std::KeySpace) {
        switch (gFocus) {
        case Focus::AllAppsButton: activate(HitAllApps, c); break;
        case Focus::Account: activate(HitAccount, c); break;
        case Focus::LockButton: activate(HitLock, c); break;
        case Focus::SettingsButton: activate(HitSettings, c); break;
        case Focus::Power: activate(HitPower, c); break;
        default: break;
        }
        return;
    }
    if (key == std::KeyUp && (gFocus == Focus::Account || gFocus == Focus::Power || gFocus == Focus::LockButton ||
                              gFocus == Focus::SettingsButton)) {
        gFocus = count ? Focus::Pinned : Focus::Search;
        gPinnedFocus = count ? count - 1 : 0;
    } else if (key == std::KeyLeft || key == std::KeyRight) {
        const Focus row[] = { Focus::Account, Focus::SettingsButton, Focus::LockButton, Focus::Power };
        int at = -1;
        for (int i = 0; i < 4; ++i) {
            if (row[i] == gFocus) at = i;
        }
        if (at >= 0) {
            do {
                at += key == std::KeyLeft ? -1 : 1;
            } while (at >= 0 && at < 4 && ((row[at] == Focus::LockButton && !can_lock()) ||
                                            (row[at] == Focus::SettingsButton && !gHasSettings)));
            if (at >= 0 && at < 4) gFocus = row[at];
        }
    }
}

void menu_key(std::uint16_t key, bool shift, const Rect& c) {
    if (gPowerOpen || gAccountOpen) {
        // The small menus: Up/Down and Enter.
        const int items = gPowerOpen ? 3 : account_item_count();
        const int base = gPowerOpen ? HitPowerItem : HitAccountItem;
        int at = gHover >= base && gHover < base + items ? gHover - base : -1;
        if (key == std::KeyDown) at = at + 1 < items ? at + 1 : 0;
        if (key == std::KeyUp) at = at > 0 ? at - 1 : items - 1;
        if (key == std::KeyDown || key == std::KeyUp) gHover = base + at;
        if ((key == std::KeyEnter || key == std::KeypadEnter) && at >= 0) activate(base + at, c);
        return;
    }
    if (gConfirmLive) {
        if (key == std::KeyEnter || key == std::KeypadEnter) activate(HitConfirmOk, c);
        return;
    }
    switch (gView) {
    case View::Main:
        main_key(key, shift, c);
        return;
    case View::AllApps:
        gFocusVisible = true;
        if (key == std::KeyDown && gListFocus + 1 < gAppCount) ++gListFocus;
        if (key == std::KeyUp && gListFocus > 0) --gListFocus;
        if (key == std::KeyPageDown) gListFocus = gListFocus + list_rows(c) < gAppCount ? gListFocus + list_rows(c) : gAppCount - 1;
        if (key == std::KeyPageUp) gListFocus = gListFocus > list_rows(c) ? gListFocus - list_rows(c) : 0;
        if (key == std::KeyHome) gListFocus = 0;
        if (key == std::KeyEnd) gListFocus = gAppCount ? gAppCount - 1 : 0;
        if (key == std::KeyLeft) gView = View::Main;
        if ((key == std::KeyEnter || key == std::KeypadEnter) && gAppCount) launch_app(gOrder[gListFocus]);
        keep_list_visible(c);
        return;
    case View::Search:
        if (!gResultCount) return;
        if (key == std::KeyTab) {
            gInActions = !gInActions;
            gAction = 0;
            return;
        }
        if (key == std::KeyDown || key == std::KeyUp) {
            if (gInActions) {
                const int n = action_count(gResults[gSelected]);
                gAction = (gAction + (key == std::KeyDown ? 1 : n - 1)) % n;
            } else {
                gSelected = (gSelected + (key == std::KeyDown ? 1 : gResultCount - 1)) % gResultCount;
            }
            return;
        }
        if (key == std::KeyEnter || key == std::KeypadEnter) {
            const Result& r = gResults[gSelected];
            act(r, action_at(r, gInActions ? gAction : 0));
        }
        return;
    }
}

}  // namespace

// ---- the compositor's calls ---------------------------------------------------

bool start_menu_open() { return gStartOpen; }
std::uint64_t start_menu_generation() { return gGeneration; }

void start_menu_theme_changed() {
    gIcons.loaded = false;
    for (int a = 0; a < gAppCount; ++a) gApps[a].iconsLoaded = false;
    changed();
}

Rect start_menu_rect(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH) {
    return card_rect(layout, screenW, screenH);
}

void start_menu_toggle() {
    if (gStartOpen) close_menu();
    else open_menu();
}

void start_menu_close() { close_menu(); }

bool start_key(const std::Event& event, const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH,
               Rect* dirty) {
    if (event.type != std::EventType::Key) return false;
    const std::uint16_t key = event.key.keycode;
    const bool release = event.key.action == std::KeyEventAction::Release;
    const bool isSuper = key == std::KeyLeftSuper || key == std::KeyRightSuper;
    const std::uint16_t mods = event.key.modifiers;
    const Rect before = card_rect(layout, screenW, screenH);

    // Super pressed and released with nothing in between toggles the menu;
    // Super with another key is a shortcut.
    if (isSuper) {
        if (!release && event.key.action == std::KeyEventAction::Press) {
            gSuperDown = true;
            gSuperAlone = true;
        } else if (release) {
            const bool tap = gSuperDown && gSuperAlone;
            gSuperDown = false;
            if (tap) {
                start_menu_toggle();
                *dirty = dirty->unite(before);
                return true;
            }
        }
        return gStartOpen;
    }
    if (!release && gSuperDown) gSuperAlone = false;

    if (!gStartOpen) {
        if (!release && key == std::KeyEscape && (mods & std::KeyModifierControl) && !(mods & std::KeyModifierShift)) {
            open_menu();
            *dirty = dirty->unite(before);
            return true;
        }
        return false;
    }

    // Open: every key is the menu's (the keyboard is grabbed).
    if (release) return true;
    const bool ctrl = (mods & std::KeyModifierControl) != 0;
    const bool alt = (mods & std::KeyModifierAlt) != 0;
    if (key == std::KeyEscape) {
        if (ctrl) close_menu(); else escape();
    } else if (key == std::KeyBackspace) {
        backspace(ctrl);
    } else if (ctrl && key == std::KeyK) {
        set_query("> ", 2);   // a command, run in a new Terminal
    } else if (ctrl && key == std::KeyV) {
        // The clipboard's text, its first line.
        char text[sizeof(gQuery)] = {};
        const std::int64_t got = ic_get(0, "text/plain", text, sizeof(text) - 1);
        const std::size_t length = got <= 0 ? 0
                                   : static_cast<std::size_t>(got) < sizeof(text) - 1 ? static_cast<std::size_t>(got)
                                                                                     : sizeof(text) - 1;
        char line[sizeof(gQuery)] = {};
        std::size_t n = 0;
        for (std::size_t i = 0; i < length && n + 1 < sizeof(line) && text[i] != '\n' && text[i] != '\r'; ++i) {
            line[n++] = text[i];
        }
        line[n] = '\0';
        if (n) type_text(line);
    } else if (!ctrl && !alt && event.key.text[0] != '\0' && key != std::KeyEnter && key != std::KeypadEnter &&
               key != std::KeyTab && !(key == std::KeySpace && gView == View::Main && gFocus != Focus::Search)) {
        char text[sizeof(event.key.text) + 1] = {};
        std::memcpy(text, event.key.text, sizeof(event.key.text));
        if (!(gView == View::AllApps && gQueryLength == 0 && jump_letter(text, before))) {
            type_text(text);
        }
    } else {
        menu_key(key, (mods & std::KeyModifierShift) != 0, before);
    }
    changed();
    *dirty = dirty->unite(before);
    return true;
}

bool start_pointer(const std::Event& event, std::uint16_t previousButtons, const TaskbarLayout& layout,
                   std::uint32_t screenW, std::uint32_t screenH, Rect* dirty) {
    if (!gStartOpen || event.type != std::EventType::Pointer) return false;
    const Rect c = card_rect(layout, screenW, screenH);
    const int x = event.pointer.x, y = event.pointer.y;
    const std::uint16_t pressedNow = event.pointer.buttons & ~previousButtons;
    const int hit = hit_test(c, x, y);
    if (hit != gHover && !(gPowerOpen && hit == HitNone && gHover >= HitPowerItem && gHover < HitPowerItem + 3 &&
                           !pressedNow)) {
        gHover = hit;
        changed();
        *dirty = dirty->unite(c);
    }
    if (event.pointer.action == std::PointerEventAction::Scroll && gView == View::AllApps && c.contains(x, y)) {
        const int step = event.pointer.deltaY > 0 ? -1 : 1;
        const int top = gListTop + step;
        if (top >= 0 && top <= gAppCount - list_rows(c)) {
            gListTop = top;
            changed();
            *dirty = dirty->unite(c);
        }
        return true;
    }
    if (!pressedNow) {
        return c.contains(x, y) || (gPowerOpen && power_menu(c).contains(x, y));
    }
    *dirty = dirty->unite(c);
    if (hit == HitNone) {
        // Elsewhere: closes. The taskbar's own controls still work (the
        // start button toggles, so it closes here and stays closed).
        close_menu();
        const TaskbarHit bar = taskbar_hit(layout, x, y);
        return bar.kind == TaskbarHitKind::None || bar.kind == TaskbarHitKind::Start || bar.kind == TaskbarHitKind::Bar;
    }
    // A right press on an app: its menu (pin, unpin, move to the front).
    if ((pressedNow & 0x2u) != 0) {
        gMenuOpen = false;
        if (hit >= HitPinned && hit < HitPinned + kMaxPinned) {
            open_app_menu(c, gPinned[hit - HitPinned], x, y, true);
        } else if (hit >= HitList && hit < HitList + kMaxApps) {
            open_app_menu(c, gOrder[hit - HitList], x, y, false);
        } else if (hit >= HitResult && hit < HitResult + kMaxResults && gResults[hit - HitResult].kind == ResultKind::App) {
            open_app_menu(c, gResults[hit - HitResult].app, x, y, false);
        }
        changed();
        return true;
    }
    if ((pressedNow & 0x1u) == 0) return true;   // only the left button acts
    if (gMenuOpen && !(hit >= HitMenuItem && hit < HitMenuItem + 3)) {
        gMenuOpen = false;   // a press elsewhere only closes the menu
        changed();
        return true;
    }
    if (hit == HitSearch) {
        gFocus = Focus::Search;
        gFocusVisible = false;
        changed();
        return true;
    }
    if (hit != HitPower && hit != HitAccount && !(hit >= HitPowerItem && hit < HitPowerItem + 3) &&
        !(hit >= HitAccountItem && hit < HitAccountItem + 4)) {
        gPowerOpen = gAccountOpen = false;
    }
    if (hit >= HitResult && hit < HitResult + kMaxResults) gSelected = hit - HitResult;
    gFocusVisible = false;
    activate(hit, c);
    return true;
}

// ---- drawing ------------------------------------------------------------------

namespace {

void focus_ring(ui::Canvas& canvas, const Rect& r, int radius) {
    if (!gFocusVisible) return;
    const ui::Theme& t = ui::theme();
    canvas.frame({ r.x - 4, r.y - 4, r.width + 8, r.height + 8 }, t.focus, 2, radius + 4);
}

void draw_image(ui::Canvas& canvas, const ui::Image& image, int x, int y) {
    if (image.valid()) canvas.image(image, ui::Point { x, y });
}

void draw_centered(ui::Canvas& canvas, const ui::Image& image, const Rect& box) {
    if (image.valid()) {
        canvas.image(image, ui::Point { box.x + (box.width - image.width()) / 2, box.y + (box.height - image.height()) / 2 });
    }
}

// A name with the matched part in a stronger weight.
void draw_highlighted(ui::Canvas& canvas, const Rect& box, const char* text, int at, int length, const ui::Font& normal,
                      const ui::Font& strong, ui::Color color) {
    const int textLength = static_cast<int>(std::strlen(text));
    if (at < 0 || length <= 0 || at + length > textLength) {
        canvas.text(box, text, normal, color, ui::AlignLeft | ui::AlignMiddle);
        return;
    }
    char part[160];
    int x = box.x;
    auto piece = [&](int from, int count, const ui::Font& font) {
        if (count <= 0 || x >= box.right()) return;
        const int n = count < static_cast<int>(sizeof(part)) - 1 ? count : static_cast<int>(sizeof(part)) - 1;
        std::memcpy(part, text + from, static_cast<std::size_t>(n));
        part[n] = '\0';
        canvas.text({ x, box.y, box.right() - x, box.height }, part, font, color, ui::AlignLeft | ui::AlignMiddle);
        x += font.width(part);
    };
    piece(0, at, normal);
    piece(at, length, strong);
    piece(at + length, textLength - at - length, normal);
}

void draw_search_box(ui::Canvas& canvas, const Rect& c) {
    const ui::Theme& t = ui::theme();
    const Rect box = search_box(c);
    const bool active = gView != View::AllApps || gQueryLength;
    canvas.fill_rounded(box, t.radius, t.field);
    canvas.frame(box, active ? t.accent : t.borderControl, active ? 2 : 1, t.radius);
    // Empty: an 18 px magnifier, the text at 44; typing (Figma 04): 16 px
    // at 13, the text at 37.
    if (gQueryLength) draw_image(canvas, gIcons.search, box.x + 13, box.y + 14);
    else draw_image(canvas, gIcons.fieldSearch, box.x + 16, box.y + 13);
    const int textX = gQueryLength ? 37 : 44;
    const Rect text = { box.x + textX, box.y + 14, box.width - textX - 66, 16 };
    if (gQueryLength) {
        canvas.text(text, gQuery, t.fontMedium(), t.text, ui::AlignLeft | ui::AlignMiddle);
        // Esc, as a key cap 13 from the right (Figma 04).
        const Rect cap = { box.right() - 13 - 34, box.y + 12, 34, 20 };
        canvas.fill_rounded(cap, 4, t.subtle);
        canvas.frame(cap, t.border, 1, 4);
        canvas.text(cap, "Esc", mono_small(), t.color("text/strong", t.text), ui::AlignCenter | ui::AlignMiddle);
    } else {
        canvas.text(text, "Search apps, files and settings", t.fontMedium(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        // The key that opens it, as a key cap 10 from the right.
        const Rect cap = { box.right() - 10 - 47, box.y + 11, 47, 22 };
        canvas.frame(cap, t.border, 1, 4);
        canvas.text({ cap.x, cap.y + 3, cap.width, 16 }, "Super", mono_small(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
    }
    if (active) {
        const int caretX = text.x + (gQueryLength ? t.fontMedium().width(gQuery) : 0);
        if (caretX < box.right() - 8) canvas.fill({ caretX, box.y + 13, 2, 18 }, t.text);
    }
}

// A header's ghost button: its label, then a 14 px chevron 6 after it.
void draw_ghost_link(ui::Canvas& canvas, const Rect& r, const char* label, bool hover) {
    const ui::Theme& t = ui::theme();
    if (hover) canvas.fill_rounded(r, t.radius, t.subtle);
    canvas.text({ r.x + 8, r.y + 6, r.width - 30, 16 }, label, t.fontMedium(), t.color("text/strong", t.text),
                ui::AlignLeft | ui::AlignMiddle);
    draw_image(canvas, gIcons.chevronSmall, r.right() - 22, r.y + 7);
}

void draw_button(ui::Canvas& canvas, const Rect& r, const char* label, const ui::Image* leading, const ui::Image* trailing,
                 bool hover) {
    const ui::Theme& t = ui::theme();
    canvas.fill_rounded(r, t.rowRadius, hover ? t.controlHover : t.subtle);
    int x = r.x + 10;
    if (leading) {
        draw_image(canvas, *leading, r.x + 8, r.y + (r.height - 16) / 2);
        x = r.x + 28;
    }
    canvas.text({ x, r.y, r.width - (x - r.x) - (trailing ? 26 : 8), r.height }, label, t.fontMedium(), t.text,
                ui::AlignLeft | ui::AlignMiddle);
    if (trailing) draw_image(canvas, *trailing, r.right() - 24, r.y + (r.height - 16) / 2);
}

// "10:20" today, "Yesterday", else "27 Nov": when a recent file last changed.
void recent_when(const char* path, char* out, std::size_t size) {
    out[0] = '\0';
    std::Stat st = {};
    if (std::stat(path, &st) == fail || st.st_mtime == 0) return;
    const std::int64_t local = std::tz::local(static_cast<std::int64_t>(st.st_mtime));
    const std::uint64_t day = static_cast<std::uint64_t>(local / 86400), today = static_cast<std::uint64_t>(std::tz::local_now() / 86400);
    const std::Time::DateTime at = std::Time::from_unix(static_cast<std::uint64_t>(local));
    if (day == today) {
        char text[16] = {};
        std::tz::clock_text(text, sizeof(text), local, false);
        copy(out, size, text);
    } else if (day + 1 == today) {
        copy(out, size, "Yesterday");
    } else {
        static const char* const kMonths[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        char text[12] = {};
        int n = 0;
        if (at.day >= 10) text[n++] = static_cast<char>('0' + at.day / 10);
        text[n++] = static_cast<char>('0' + at.day % 10);
        text[n++] = ' ';
        copy(text + n, sizeof(text) - n, kMonths[(at.month + 11) % 12]);
        copy(out, size, text);
    }
}

// Where a recent file is: its folder under the home one as "Projects /
// zandex" ("Documents"), else its folder's path.
void recent_where(const char* path, char* out, std::size_t size) {
    char dir[IS_VALUE_MAX] = {};
    copy(dir, sizeof(dir), path);
    char* cut = last_of(dir, '/');
    if (cut) *(cut == dir ? cut + 1 : cut) = '\0';
    const char* home = home_dir();
    const std::size_t n = std::strlen(home);
    const char* rel = nullptr;
    if (std::strncmp(dir, home, n) == 0 && (dir[n] == '/' || dir[n] == '\0')) rel = dir[n] == '/' ? dir + n + 1 : "";
    if (!rel) {
        copy(out, size, dir);
        return;
    }
    if (!rel[0]) {
        copy(out, size, "Home");
        return;
    }
    out[0] = '\0';
    for (const char* p = rel; *p; ++p) {
        if (*p == '/') append(out, size, " / ");
        else {
            const char ch[2] = { *p, '\0' };
            append(out, size, ch);
        }
    }
}

// The kind a recent file is drawn as (Figma: text, image, code).
const ui::Image& recent_icon(const char* path) {
    if (is_dir(path)) return gIcons.recentFolder;
    const char* dot = last_of(path, '.');
    if (!dot) return gIcons.recentFile;
    static const char* const kImages[] = { ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".svg", ".webp" };
    static const char* const kCode[] = { ".sh", ".c", ".h", ".cpp", ".hpp", ".cc", ".py", ".js", ".ts", ".rs",
                                         ".go", ".java", ".lua", ".json", ".toml", ".yml", ".yaml", ".cmake" };
    static const char* const kText[] = { ".txt", ".md", ".log", ".csv", ".ini", ".cfg", ".conf" };
    for (const char* e : kImages) if (std::strcmp(dot, e) == 0) return gIcons.recentImage;
    for (const char* e : kCode) if (std::strcmp(dot, e) == 0) return gIcons.recentCode;
    for (const char* e : kText) if (std::strcmp(dot, e) == 0) return gIcons.recentText;
    return gIcons.recentFile;
}

void draw_main(ui::Canvas& canvas, const Rect& c) {
    const ui::Theme& t = ui::theme();
    const ui::Color strong = t.color("text/strong", t.text);
    // Pinned: its heading (SemiBold 14, -0.5%) and All apps.
    canvas.text({ c.x + kInset, header_y(c) + 4, 200, 20 }, "Pinned", t.fontTitle(), t.text, ui::AlignLeft | ui::AlignMiddle,
                -0.07f);
    draw_ghost_link(canvas, all_apps_button(c), "All apps", gHover == HitAllApps);
    if (gFocus == Focus::AllAppsButton) focus_ring(canvas, all_apps_button(c), t.radius);
    const int count = pinned_visible(c);
    if (count == 0) {
        canvas.text({ c.x + kInset, grid_top(c), c.width - 2 * kInset, 40 },
                    "Pin apps you use often: right-click any app in All apps.", t.font(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
    }
    // A cell: its 48 px tile (raised, a quiet line, 12 round) with the app's
    // 24 px icon, its name in Medium 12 under it; the cell fills under the
    // pointer.
    for (int i = 0; i < count; ++i) {
        App& app = gApps[gPinned[i]];
        app_icons(app);
        const Rect cell = pinned_cell(c, i);
        const bool focused = gFocus == Focus::Pinned && gPinnedFocus == i;
        if (gHover == HitPinned + i || (focused && gFocusVisible)) canvas.fill_rounded(cell, t.radius, t.subtle);
        const Rect tile = { cell.x + 26, cell.y + 12, 48, 48 };
        canvas.fill_rounded(tile, t.tileRadius, t.subtle);
        canvas.frame(tile, t.divider, 1, t.tileRadius);
        draw_centered(canvas, app.tile, tile);
        canvas.text({ cell.x, cell.y + 68, cell.width, 16 }, app.name, t.fontSmallMedium(), strong,
                    ui::AlignCenter | ui::AlignMiddle);
        if (focused) focus_ring(canvas, cell, t.radius);
    }
    if (!recent_shown()) return;
    // Recent: its heading and More, then a row a file: its kind on a 28 px
    // tile, its name (Regular 13) over its folder (Regular 12), when it
    // changed on the right (JetBrains Mono 12).
    canvas.text({ c.x + kInset, recent_heading_y(c) + 4, 200, 20 }, "Recent", t.fontTitle(), t.text,
                ui::AlignLeft | ui::AlignMiddle, -0.07f);
    draw_ghost_link(canvas, more_button(c), "More", gHover == HitMore);
    for (int i = 0; i < recent_count(); ++i) {
        const Rect r = recent_rect(c, i);
        if (gHover == HitRecent + i) canvas.fill_rounded(r, t.radius, t.subtle);
        const Rect tile = { r.x + 8, r.y + 8, 28, 28 };
        canvas.fill_rounded(tile, 6, t.subtle);
        draw_centered(canvas, recent_icon(gRecent[i]), tile);
        char when[16];
        recent_when(gRecent[i], when, sizeof(when));
        const int whenW = when[0] ? mono12().width(when) : 0;
        const char* slash = last_of(gRecent[i], '/');
        canvas.text({ r.x + 48, r.y + 4, r.width - 56 - whenW - 12, 20 }, slash ? slash + 1 : gRecent[i], t.font(), t.text,
                    ui::AlignLeft | ui::AlignMiddle);
        char where[IS_VALUE_MAX] = {};
        recent_where(gRecent[i], where, sizeof(where));
        canvas.text({ r.x + 48, r.y + 24, r.width - 56 - whenW - 12, 16 }, where, t.fontSmall(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
        if (when[0]) {
            canvas.text({ r.right() - 8 - 120, r.y + 14, 120, 16 }, when, mono12(), t.textDim,
                        ui::AlignRight | ui::AlignMiddle);
        }
    }
}

void draw_all_apps(ui::Canvas& canvas, const Rect& c) {
    const ui::Theme& t = ui::theme();
    draw_button(canvas, back_button(c), "Back", &gIcons.back, nullptr, gHover == HitBack);
    canvas.text({ c.x + 120, c.y + 80, 200, 28 }, "All apps", t.fontTitle(), t.text, ui::AlignLeft | ui::AlignMiddle);
    const int rows = list_rows(c);
    char previous = 0;
    for (int v = 0; v < rows; ++v) {
        const int i = gListTop + v;
        if (i >= gAppCount) break;
        App& app = gApps[gOrder[i]];
        app_icons(app);
        const Rect row = list_row(c, v);
        const bool focused = gFocusVisible && gListFocus == i;
        if (gHover == HitList + i || focused) canvas.fill_rounded(row, t.rowRadius, t.subtle);
        // The first app of each letter has the letter beside it.
        const char letter = static_cast<char>(lower(app.name[0]) - 'a' + 'A');
        const char before = i > 0 ? static_cast<char>(lower(gApps[gOrder[i - 1]].name[0]) - 'a' + 'A') : 0;
        if (letter != before || v == 0) {
            if (letter != previous) {
                const char text[2] = { letter, '\0' };
                canvas.text({ c.x + 16, row.y, 36, row.height }, text, t.fontMedium(), t.accent,
                            ui::AlignCenter | ui::AlignMiddle);
            }
        }
        previous = letter;
        const Rect tile = { row.x + 6, row.y + 4, 32, 32 };
        canvas.fill_rounded(tile, t.radius, t.accentSoft);
        draw_centered(canvas, app.row, tile);
        canvas.text({ row.x + 50, row.y, row.width - 60, row.height }, app.name, t.font(), t.text,
                    ui::AlignLeft | ui::AlignMiddle);
        if (app.note[0]) {
            const int noteX = row.x + 50 + t.font().width(app.name) + 10;
            canvas.text({ noteX, row.y, row.right() - noteX - 8, row.height }, app.note, t.fontSmall(), t.textDim,
                        ui::AlignLeft | ui::AlignMiddle);
        }
        if (focused) focus_ring(canvas, row, t.rowRadius);
    }
    if (gAppCount > rows) {
        const int trackY = c.y + kListTop + 4;
        const int trackH = rows * kListRow - 8;
        const int thumbH = trackH * rows / gAppCount;
        const int thumbY = trackY + (trackH - thumbH) * gListTop / (gAppCount - rows);
        canvas.fill_rounded({ c.right() - 8, thumbY, 3, thumbH }, 2, t.thumb);
    }
}

// Icons for the results, loaded once each (a path, a size, a colour).
const ui::Image& cached_icon(const char* path, int size, ui::Color colour) {
    struct Entry { char path[160]; int size; std::uint32_t colour; ui::Image image; };
    static Entry entries[48];
    static int count = 0, next = 0;
    const std::uint32_t key = (static_cast<std::uint32_t>(colour.r) << 16) | (colour.g << 8) | colour.b;
    for (int i = 0; i < count; ++i) {
        if (entries[i].size == size && entries[i].colour == key && std::strcmp(entries[i].path, path) == 0) {
            return entries[i].image;
        }
    }
    Entry& e = entries[count < 48 ? count++ : (next++ % 48)];
    copy(e.path, sizeof(e.path), path);
    e.size = size;
    e.colour = key;
    e.image = ui::Image();
    tinted(e.image, path, size, colour);
    return e.image;
}
const ui::Image& named_icon(const char* name, int size, ui::Color colour) {
    char path[160] = INSTANTOS_ICONS_DIR;
    append(path, sizeof(path), name);
    append(path, sizeof(path), ".svg");
    return cached_icon(path, size, colour);
}

// "4 KB", "18 MB": a file's size.
void size_text(std::uint64_t bytes, char* out, std::size_t size) {
    static const char* const kUnits[] = { "B", "KB", "MB", "GB" };
    int unit = 0;
    std::uint64_t v = bytes;
    while (v >= 1024 && unit < 3) { v = (v + 512) / 1024; ++unit; }
    char digits[24] = {};
    int k = 0;
    char rev[24];
    do { rev[k++] = static_cast<char>('0' + v % 10); v /= 10; } while (v && k < 23);
    for (int i = 0; i < k; ++i) digits[i] = rev[k - 1 - i];
    copy(out, size, digits);
    append(out, size, " ");
    append(out, size, kUnits[unit]);
}

void result_texts(const Result& r, char* title, std::size_t titleSize, char* sub, std::size_t subSize) {
    title[0] = sub[0] = '\0';
    switch (r.kind) {
    case ResultKind::App:
        copy(title, titleSize, gApps[r.app].name);
        copy(sub, subSize, "App");
        return;
    case ResultKind::Setting:
        copy(title, titleSize, kSettings[r.setting].title);
        copy(sub, subSize, kSettings[r.setting].path);
        return;
    case ResultKind::File:
    case ResultKind::Folder: {
        // Its folder as Recent shows it ("Documents"), and its size.
        const FileEntry& f = gFiles[r.file];
        copy(title, titleSize, f.name);
        recent_where(f.path, sub, subSize);
        if (r.kind == ResultKind::File) {
            std::Stat st = {};
            if (std::stat(f.path, &st) != fail) {
                char size[24];
                size_text(st.st_size, size, sizeof(size));
                append(sub, subSize, " \xC2\xB7 ");
                append(sub, subSize, size);
            }
        }
        return;
    }
    case ResultKind::Web:
        copy(title, titleSize, "Search the web for \xE2\x80\x9C");
        append(title, titleSize, gQuery);
        append(title, titleSize, "\xE2\x80\x9D");
        copy(sub, subSize, "Opens in Browser");
        return;
    case ResultKind::Command: {
        const char* command = gQuery;
        while (*command == ' ' || *command == '>') ++command;
        copy(title, titleSize, command[0] ? command : "Type a command");
        copy(sub, subSize, "Runs in Terminal");
        return;
    }
    case ResultKind::RunInTerminal:
        copy(title, titleSize, "Run \xE2\x80\x9C");
        append(title, titleSize, gQuery);
        append(title, titleSize, "\xE2\x80\x9D in Terminal");
        copy(sub, subSize, "Command");
        return;
    case ResultKind::SearchFiles:
        copy(title, titleSize, "Search in Files");
        copy(sub, subSize, "Nothing else matches");
        return;
    }
}

// A result's icon: 28 px for the best match, 14 for a row (Figma 04).
const ui::Image& result_icon(const Result& r, bool big) {
    const ui::Theme& t = ui::theme();
    const int size = big ? 28 : 14;
    const ui::Color strong = t.color("text/strong", t.text);
    switch (r.kind) {
    case ResultKind::App: {
        App& app = gApps[r.app];
        const std::size_t length = std::strlen(app.icon);
        if (length > 4 && std::strcmp(app.icon + length - 4, ".png") == 0) {   // a picture keeps its colours
            app_icons(app);
            return big ? app.big : app.row;
        }
        return cached_icon(app.icon[0] ? app.icon : INSTANTOS_ICONS_DIR "app.svg", size, app_colour(app));
    }
    case ResultKind::Setting: return named_icon(kSettings[r.setting].icon, size, strong);
    case ResultKind::Web: return named_icon("globe", size, t.color("app/teal", t.accent));
    case ResultKind::Folder: return named_icon("folder", size, t.color("app/blue", t.accent));
    case ResultKind::File: {
        const char* name = gFiles[r.file].name;
        const char* dot = last_of(name, '.');
        static const char* const kImages[] = { ".png", ".jpg", ".jpeg", ".gif", ".svg", ".webp" };
        static const char* const kCode[] = { ".sh", ".c", ".h", ".cpp", ".hpp", ".py", ".js", ".ts", ".rs", ".go", ".lua", ".json" };
        static const char* const kPackages[] = { ".ipkg", ".zip", ".tar", ".gz", ".xz", ".iso" };
        if (dot) {
            for (const char* e : kImages) if (compare_names(dot, e) == 0) return named_icon("image", size, t.color("app/violet", t.accent));
            for (const char* e : kCode) if (compare_names(dot, e) == 0) return named_icon("code", size, t.color("app/green", t.accent));
            for (const char* e : kPackages) if (compare_names(dot, e) == 0) return named_icon("package", size, t.color("app/violet", t.accent));
        }
        return named_icon(text_like(name) ? "file-text" : "file", size, strong);
    }
    case ResultKind::Command:
    case ResultKind::RunInTerminal: return named_icon("terminal", size, t.color("app/green", t.accent));
    case ResultKind::SearchFiles: return named_icon("search", size, strong);
    }
    return named_icon("app", size, strong);
}

// The best match's button `i`: primary (the accent) or secondary (raised).
void draw_action_button(ui::Canvas& canvas, const Rect& r, const char* label, bool primary, bool hover, bool focused) {
    const ui::Theme& t = ui::theme();
    if (primary) {
        canvas.fill_rounded(r, t.radius, hover ? t.accentHover : t.accent);
    } else {
        canvas.fill_rounded(r, t.radius, hover ? t.controlHover : t.subtle);
        canvas.frame(r, t.border, 1, t.radius);
    }
    canvas.text(r, label, t.fontMedium(), primary ? t.accentText : t.color("text/primary", t.text),
                ui::AlignCenter | ui::AlignMiddle);
    if (focused) focus_ring(canvas, r, t.radius);
}

void draw_search(ui::Canvas& canvas, const Rect& c) {
    const ui::Theme& t = ui::theme();
    if (gResultCount == 0) return;
    const ui::Color ink = t.color("text/primary", t.text);
    const ui::Color strong = t.color("text/strong", t.text);
    for (int i = 0; i < gResultCount; ++i) {
        const Result& r = gResults[i];
        const Rect row = result_rect(c, i);
        char title[200], sub[200];
        result_texts(r, title, sizeof(title), sub, sizeof(sub));
        if (i == 0) {
            // The best match: the selection's card, the icon on a white 56 px
            // tile, "Best match", the name (SemiBold 18) over what it is, its
            // two first actions.
            const bool selected = gSelected == 0;
            canvas.fill_rounded(row, 12, selected ? t.selection : gHover == HitResult ? t.controlHover : t.subtle);
            const Rect tile = { row.x + 16, row.y + 18, 56, 56 };
            canvas.fill_rounded(tile, 14, t.color("overlay/bg", t.window));
            draw_centered(canvas, result_icon(r, true), tile);
            const bool command = r.kind == ResultKind::Command;
            canvas.text({ row.x + 88, row.y + 16, 300, 16 }, command ? "Command" : "Best match", t.fontSmallMedium(),
                        t.color("accent/soft-text", t.accent), ui::AlignLeft | ui::AlignMiddle);
            canvas.text({ row.x + 88, row.y + 34, 310, 24 }, title, semi18_font(), ink, ui::AlignLeft | ui::AlignMiddle,
                        -0.27f);
            canvas.text({ row.x + 88, row.y + 60, 310, 16 }, sub, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
            const int n = action_count(r) < 2 ? action_count(r) : 2;
            for (int k = 0; k < n; ++k) {
                draw_action_button(canvas, action_rect(c, k), action_label(r, action_at(r, k)), k == 0,
                                   gHover == HitAction + k, selected && gInActions && gAction == k);
            }
            continue;
        }
        const int hy = heading_y(i);
        if (hy >= 0) {
            canvas.text({ c.x + kInset, c.y + hy, 240, 16 }, group_of(i), t.fontLabel(), t.textDim,
                        ui::AlignLeft | ui::AlignMiddle);
        }
        // A row: its icon on a 28 px raised tile, the name over the detail,
        // when (files) on the right; the selection under the selected one.
        const bool selected = i == gSelected;
        if (selected) canvas.fill_rounded(row, t.radius, t.selection);
        else if (gHover == HitResult + i) canvas.fill_rounded(row, t.radius, t.subtle);
        const Rect tile = { row.x + 8, row.y + 8, 28, 28 };
        canvas.fill_rounded(tile, 6, t.subtle);
        draw_centered(canvas, result_icon(r, false), tile);
        int right = row.right() - 8;
        if (selected && gInActions) {
            for (int k = 0; k < action_count(r); ++k) {
                const Rect a = action_rect(c, k);
                if (a.x < right) right = a.x;
                draw_action_button(canvas, a, action_label(r, action_at(r, k)), false, gHover == HitAction + k,
                                   gAction == k);
            }
            right -= 8;
        } else if (r.kind == ResultKind::File || r.kind == ResultKind::Folder) {
            char when[16];
            recent_when(gFiles[r.file].path, when, sizeof(when));
            if (when[0]) {
                canvas.text({ row.right() - 8 - 120, row.y + 14, 120, 16 }, when, mono_small(), t.textDim,
                            ui::AlignRight | ui::AlignMiddle);
                right -= mono_small().width(when) + 12;
            }
        }
        canvas.text({ row.x + 48, row.y + 4, right - row.x - 48, 20 }, title, t.font(), ink, ui::AlignLeft | ui::AlignMiddle);
        canvas.text({ row.x + 48, row.y + 24, right - row.x - 48, 16 }, sub, t.fontSmall(), t.textDim,
                    ui::AlignLeft | ui::AlignMiddle);
        (void)strong;
    }
}

// The search view's footer (Figma 04): the keys, each a cap (JetBrains Mono
// 11) with what it does (Regular 12) beside it.
void draw_key_hints(ui::Canvas& canvas, const Rect& c) {
    const ui::Theme& t = ui::theme();
    const Rect f = { c.x + 1, c.bottom() - 1 - 45, c.width - 2, 45 };
    const ui::Color chrome = t.color("bg/chrome", t.canvas);
    canvas.fill_rounded(f, t.windowRadius - 1, chrome);
    canvas.fill({ f.x, f.y, f.width, t.windowRadius }, chrome);
    canvas.fill({ f.x, f.y, f.width, 1 }, t.color("overlay/border", t.border));
    struct Hint { const char* key; const char* what; };
    static const Hint kHints[] = { { "\xE2\x86\x91 \xE2\x86\x93", "Move" }, { "Enter", "Open" }, { "Tab", "Actions" },
                                   { "Ctrl K", "Run a command" } };
    int x = f.x + 20;
    for (const Hint& h : kHints) {
        const int capW = mono_small().width(h.key) + 14;
        const Rect cap = { x, f.y + 13, capW, 20 };
        canvas.fill_rounded(cap, 4, t.subtle);
        canvas.frame(cap, t.border, 1, 4);
        canvas.text(cap, h.key, mono_small(), t.color("text/strong", t.text), ui::AlignCenter | ui::AlignMiddle);
        const int w = t.fontSmall().width(h.what);
        canvas.text({ cap.right() + 6, cap.y + 2, w + 4, 16 }, h.what, t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
        x = cap.right() + 6 + w + 16;
    }
}

// The footer (Figma: 60 tall, chrome, a quiet line on top): the account's
// 32 px avatar with its initials, its name over its kind, then settings,
// lock and power.
void draw_footer(ui::Canvas& canvas, const Rect& c) {
    const ui::Theme& t = ui::theme();
    const Rect f = footer(c);
    const ui::Color chrome = t.color("bg/chrome", t.canvas);
    // The panel's bottom corners are the footer's.
    canvas.fill_rounded({ f.x, f.y, f.width, f.height }, t.windowRadius - 1, chrome);
    canvas.fill({ f.x, f.y, f.width, t.windowRadius }, chrome);
    canvas.fill({ f.x, f.y, f.width, 1 }, t.color("overlay/border", t.border));
    const Rect account = account_rect(c);
    if (gHover == HitAccount || gAccountOpen) canvas.fill_rounded(account, t.radius, t.controlHover);
    canvas.fill_circle({ f.x + 20 + 16, f.y + 15 + 16 }, 16, t.accentSoft);
    const ac_account* who = session_account();
    char letters[3] = { 'R', '\0', '\0' };
    if (who) account_initials(who, letters);
    canvas.text({ f.x + 20, f.y + 15, 32, 32 }, letters, t.fontSmallMedium(), t.color("accent/soft-text", t.accent),
                ui::AlignCenter | ui::AlignMiddle);
    const char* name = who ? (who->display_name[0] ? who->display_name : who->name) : "root";
    canvas.text({ f.x + 64, f.y + 13, 400, 20 }, name, semi13_font(), t.text, ui::AlignLeft | ui::AlignMiddle);
    canvas.text({ f.x + 64, f.y + 33, 400, 16 }, !who || (who->flags & AC_ADMIN) ? "Administrator" : "Standard user",
                t.fontSmall(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    if (gFocus == Focus::Account) focus_ring(canvas, account, t.radius);
    auto button = [&](const Rect& r, const ui::Image& image, int hit, Focus focus, bool on) {
        if (gHover == hit || on) canvas.fill_rounded(r, t.radius, t.controlHover);
        draw_centered(canvas, image, r);
        if (gFocus == focus) focus_ring(canvas, r, t.radius);
    };
    if (gHasSettings) button(settings_button(c), gIcons.footGear, HitSettings, Focus::SettingsButton, false);
    if (can_lock()) button(lock_button(c), gIcons.footLock, HitLock, Focus::LockButton, false);
    button(power_button(c), gIcons.footPower, HitPower, Focus::Power, gPowerOpen);
}

void draw_small_menu(ui::Canvas& canvas, const Rect& menu, int base, const char* const* labels,
                     const ui::Image* const* images, int count) {
    const ui::Theme& t = ui::theme();
    canvas.fill_rounded(menu, t.cardRadius, t.window);
    canvas.frame(menu, t.border, 1, t.cardRadius);
    for (int i = 0; i < count; ++i) {
        const Rect item = { menu.x + 6, menu.y + 6 + i * 40, menu.width - 12, 40 };
        if (gHover == base + i) canvas.fill_rounded(item, t.rowRadius, t.subtle);
        if (images[i]) draw_centered(canvas, *images[i], { item.x + 8, item.y + 10, 20, 20 });
        canvas.text({ item.x + 36, item.y, item.width - 44, item.height }, labels[i], t.font(), t.text,
                    ui::AlignLeft | ui::AlignMiddle);
    }
}

void draw_confirm(ui::Canvas& canvas, const Rect& c) {
    const ui::Theme& t = ui::theme();
    canvas.fill_rounded(c, t.windowRadius, ui::Color { t.scrim.b, t.scrim.g, t.scrim.r, t.scrim.a });
    const Rect m = confirm_rect(c);
    canvas.fill_rounded(m, t.cardRadius, t.window);
    canvas.frame(m, t.border, 1, t.cardRadius);
    canvas.text({ m.x + 20, m.y + 18, m.width - 40, 24 }, gConfirmAction == 1 ? "Restart?" : "Shut down?", t.fontTitle(), t.text,
                ui::AlignLeft | ui::AlignMiddle);
    canvas.text({ m.x + 20, m.y + 48, m.width - 40, 40 }, "Changes on the live system are lost when you restart.",
                t.font(), t.textDim, ui::AlignLeft | ui::AlignMiddle);
    const Rect ok = confirm_ok(c);
    canvas.fill_rounded(ok, t.radius, gHover == HitConfirmOk ? t.accentHover : t.accent);
    canvas.text(ok, gConfirmAction == 1 ? "Restart" : "Shut down", t.fontMedium(), t.accentText,
                ui::AlignCenter | ui::AlignMiddle);
    const Rect cancel = confirm_cancel(c);
    canvas.fill_rounded(cancel, t.radius, gHover == HitConfirmCancel ? t.subtle : t.window);
    canvas.frame(cancel, t.border, 1, t.radius);
    canvas.text(cancel, "Cancel", t.fontMedium(), t.text, ui::AlignCenter | ui::AlignMiddle);
}

}  // namespace

void draw_start_menu(ui::Canvas& canvas, const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH) {
    if (!gStartOpen) return;
    load_icons();
    const ui::Theme& t = ui::theme();
    const Rect c = card_rect(layout, screenW, screenH);
    // Figma: two drop shadows (6 px blur 2 down at 8%, 56 px blur 24 down
    // at 14%, in ink), the panel in the overlay colour with its border.
    const ui::Color ink = t.color("text/primary", t.text);
    draw_drop_shadow(canvas, c, t.windowRadius, 56, 24, t.shadow, 0.14f);
    draw_drop_shadow(canvas, c, t.windowRadius, 6, 2, t.shadow, 0.08f);
    canvas.fill_rounded(c, t.windowRadius, t.color("overlay/bg", t.window));
    draw_search_box(canvas, c);
    if (gView == View::Main) draw_main(canvas, c);
    else if (gView == View::AllApps) draw_all_apps(canvas, c);
    else draw_search(canvas, c);
    if (gFocus == Focus::Search && gFocusVisible && gView == View::Main) focus_ring(canvas, search_box(c), t.radius);
    if (gView == View::Search) draw_key_hints(canvas, c);
    else draw_footer(canvas, c);
    canvas.frame(c, t.color("overlay/border", t.border), 1, t.windowRadius);
    if (gPowerOpen) {
        const bool update = update_ready();
        const char* const labels[] = { "Sign out", update ? "Update and restart" : "Restart",
                                       update ? "Update and shut down" : "Shut down" };
        const ui::Image* const images[] = { &gIcons.logOut, &gIcons.restart, &gIcons.power };
        draw_small_menu(canvas, power_menu(c), HitPowerItem, labels, images, 3);
    }
    if (gAccountOpen) {
        AccountItem items[4];
        const int n = account_items(items);
        const char* labels[4];
        const ui::Image* images[4];
        for (int i = 0; i < n; ++i) {
            switch (items[i]) {
            case AccountItem::Settings: labels[i] = "Account settings"; images[i] = &gIcons.gear; break;
            case AccountItem::Lock: labels[i] = "Lock"; images[i] = &gIcons.lock; break;
            case AccountItem::Switch: labels[i] = "Switch user"; images[i] = &gIcons.users; break;
            case AccountItem::SignOut: labels[i] = "Sign out"; images[i] = &gIcons.logOut; break;
            }
        }
        draw_small_menu(canvas, account_menu(c), HitAccountItem, labels, images, n);
    }
    if (gMenuOpen) {
        const char* labels[3];
        const ui::Image* images[3];
        for (int i = 0; i < gMenuCount; ++i) {
            labels[i] = gMenuActions[i] == MenuAction::Pin     ? "Pin to Start"
                        : gMenuActions[i] == MenuAction::Unpin ? "Unpin from Start"
                                                               : "Move to the front";
            images[i] = gMenuActions[i] == MenuAction::Pin ? &gIcons.plus : gMenuActions[i] == MenuAction::Unpin ? &gIcons.close : &gIcons.back;
        }
        draw_small_menu(canvas, menu_rect(c), HitMenuItem, labels, images, gMenuCount);
    }
    if (gConfirmLive) draw_confirm(canvas, c);
}
