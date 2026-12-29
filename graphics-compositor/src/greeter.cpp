// The sign-in, lock and first-start screens, and the sessions behind them
// (Figma "Sign-in & accounts", 07a-07e; the first start is onboarding,
// "09 · Boot & onboarding" 10a-10d: Welcome, Your account, Root password,
// then "Hi, NAME" while the desktop starts). The compositor draws them over
// everything, as the start menu: only it may draw on the whole screen.
//
// They are on when login starts the compositor with --greeter. At the start:
// the tests' account (QEMU fw_cfg opt/instantos/autologin) signs in at once;
// an installed system without accounts runs the onboarding (10a-10d); an account that
// signs in by itself does; else the lock screen (07b), then the sign-in
// (07a). The live image has one account, Live, without a password: its card
// has a Sign in button. Apps start as the signed-in account (/bin/runas).
// Lock (Super+L) keeps the session; Switch user too, and when someone else
// signs in the first one's windows are minimized until they come back; Sign
// out closes the account's windows and ends its processes.
#include "common.hpp"
#include "hosted.hpp"
#include <timezone.hpp>
#include <zandex/process.h>

#include <instantos/accounts.h>
#include <ui/app.hpp>
#ifdef INSTANTOS_MLIBC
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#endif

namespace {

enum class Phase { Desktop, Setup, Lock, SignIn };

constexpr int kMaxSessions = 8;
constexpr int kMaxTries = 5;
constexpr std::uint64_t kWaitMs = 60000;   // "... before a 1-minute wait"

struct Session {
    ac_account account;
    std::uint64_t minimized[64];   // the windows minimized when someone else signed in
    int minimizedCount;
};

bool gEnabled = false;
Phase gPhase = Phase::Desktop;
std::uint64_t gGeneration = 1;
bool gWallpaperChanged = false;

ac_account gUsers[AC_MAX];
int gUserCount = 0;       // those on the sign-in screen (not hidden)
int gSelected = 0;
bool gOtherUser = false;  // "Other user…": a name and a password

Session gSessions[kMaxSessions];
int gSessionCount = 0;
int gActive = -1;         // the session on screen, -1: none

// The fields: the password (sign-in), the other user's name, the setup form.
struct Field {
    char text[128];
    std::size_t length;
    bool secret;
};
enum FieldId { FPassword, FOtherName, FName, FUser, FNew, FConfirm, FRoot, FRootConfirm, FCount };
// Focus beyond the fields (onboarding): its check boxes and buttons.
enum { FocusCheck = FCount, FocusNext, FocusBack, FocusRootCheck };
// The onboarding's steps.
enum class Step { Welcome, Account, Root, Ready };
Step gStep = Step::Welcome;
bool gSameAsAccount = false;   // 10c: root takes the account's password
std::uint64_t gReadyAt = 0;    // 10d shown since
ac_account gReadyAccount = {};
Field gFields[FCount];
int gFocusField = FPassword;
bool gUserEdited = false;     // the setup's user name was typed, not derived
bool gAutoLogin = false;      // the setup's check box
char gWelcomeFor[32] = {};    // the account made this boot: its first sign-in opens /bin/welcome
char gError[160] = {};
char gWarning[80] = {};
int gTries = 0;
std::uint64_t gWaitUntil = 0;
bool gCaps = false;
// The sign-in form's extras (Figma 01 Lock screen, 10 Wrong password, 11
// Choose user): the accounts as cards, the password shown, and the box
// under the field for a forgotten password or a recovery key.
enum class Notice { None, Forgot, Recovery };
Notice gNotice = Notice::None;
bool gChoosing = false;
bool gReveal = false;
bool gPowerOpen = false;
int gHover = -1;
int gLastMinute = -1;
int gLastWaitShown = -1;

ui::Font gClockFont, gHeadingFont, gTitleFont, gHeroFont, gLeadFont, gSemi13, gSemi18;
ui::Image gMarkBig, gMarkMid, gMark, gNetwork, gVolume, gPower, gAccess, gLock, gRestart, gAlert, gArrowUp, gClock, gUser, gInfo;
// The sign-in screens' icons, 16 px unless named otherwise.
ui::Image gNetworkOff, gSwitchUser, gEye, gEyeOff, gGo, gCapsAlert, gErrorIcon, gNoticeIcon, gGuest;
bool gAssets = false;

void changed() { ++gGeneration; }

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

void clear_field(int id) {
    volatile char* p = gFields[id].text;
    for (std::size_t i = 0; i < sizeof(gFields[id].text); ++i) p[i] = 0;
    gFields[id].length = 0;
}

void set_field(int id, const char* text) {
    copy(gFields[id].text, sizeof(gFields[id].text), text);
    gFields[id].length = std::strlen(gFields[id].text);
}

void grab(bool on) {
    std::compositor_control_window(0, on ? std::WindowControlAction::GrabKeyboard
                                         : std::WindowControlAction::ReleaseKeyboard);
}

void icon(ui::Image& image, const char* name, int size, ui::Color color) {
    char path[160] = INSTANTOS_ICONS_DIR;
    append(path, sizeof(path), name);
    append(path, sizeof(path), ".svg");
    if (image.load_svg(path, size, size)) image.tint(color);
}

void load_assets() {
    if (gAssets) return;
    gAssets = true;
    const ui::Theme& t = ui::theme();
    // Medium, as in the design; Regular when the Medium file is missing.
    if (!gClockFont.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Medium.ttf", 112.0f)) {
        gClockFont.load_em(INSTANTOS_FONTS_DIR "JetBrainsMono-Regular.ttf", 112.0f);
    }
    gHeadingFont.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 18.0f);
    gTitleFont.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 30);
    gHeroFont.load(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 44);
    gLeadFont.load(INSTANTOS_FONTS_DIR "Inter-Regular.ttf", 17);
    icon(gMark, "zandex-mark", 20, t.accentText);
    icon(gMarkBig, "zandex-mark", 40, t.accentText);
    icon(gMarkMid, "zandex-mark", 24, t.accentText);
    icon(gNetwork, "network", 20, t.text);
    icon(gVolume, "volume-2", 20, t.text);
    icon(gPower, "power", 20, t.text);
    icon(gAccess, "accessibility", 20, t.text);
    icon(gLock, "lock", 14, t.textDim);
    icon(gRestart, "reload", 20, t.text);
    icon(gAlert, "alert", 16, t.danger);
    icon(gArrowUp, "up", 16, t.warning);
    icon(gClock, "clock", 16, t.textDim);
    icon(gUser, "user", 24, t.textDim);
    icon(gInfo, "info", 16, t.info);
    gSemi13.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 13.0f);
    gSemi18.load_em(INSTANTOS_FONTS_DIR "Inter-SemiBold.ttf", 18.0f);
    const ui::Color strong = t.color("text/strong", t.text);
    icon(gNetwork, "network", 16, strong);
    icon(gNetworkOff, "network-off", 16, strong);
    icon(gSwitchUser, "user", 16, strong);
    icon(gAccess, "accessibility", 16, strong);
    icon(gPower, "power", 16, strong);
    icon(gEye, "eye", 16, t.textDim);
    icon(gEyeOff, "eye-off", 16, t.textDim);
    icon(gGo, "arrow-right", 16, t.accentText);
    icon(gCapsAlert, "alert", 14, t.warning);
    icon(gErrorIcon, "x-circle", 16, t.danger);
    icon(gNoticeIcon, "info", 16, t.info);
    icon(gGuest, "user", 28, strong);
}

const ui::Font& semi13() { return gSemi13.valid() ? gSemi13 : ui::theme().fontTitle(); }
const ui::Font& semi18() { return gSemi18.valid() ? gSemi18 : ui::theme().fontHeading(); }

const ui::Font& heading() { return gHeadingFont.valid() ? gHeadingFont : ui::theme().fontHeading(); }
const ui::Font& title() { return gTitleFont.valid() ? gTitleFont : ui::theme().fontHeading(); }

// The accounts on the sign-in screen.
void read_users() {
    ac_account all[AC_MAX];
    const int n = ac_list(all, AC_MAX);
    gUserCount = 0;
    for (int i = 0; i < n && i < AC_MAX; ++i) {
        if (!(all[i].flags & AC_HIDDEN)) gUsers[gUserCount++] = all[i];
    }
    if (gSelected >= gUserCount) gSelected = 0;
}

int find_user(std::uint32_t uid) {
    for (int i = 0; i < gUserCount; ++i) {
        if (gUsers[i].uid == uid) return i;
    }
    return -1;
}

std::uint64_t now_ms() { return std::gettime(); }

// ---- sessions -------------------------------------------------------------------

int session_of(std::uint32_t uid) {
    for (int i = 0; i < gSessionCount; ++i) {
        if (gSessions[i].account.uid == uid) return i;
    }
    return -1;
}

// Process -> account, cached (windows know their owner's pid).
struct OwnerCache {
    std::uint32_t pid;
    std::uint32_t uid;
};
OwnerCache gOwners[256];
int gOwnerCount = 0;
std::uint64_t gOwnersAt = 0;   // when the list was last read (ms)

// At most twice a second: the list walks every process (their resident
// memory too, under the kernel's lock), and a window made by a thread (a
// game's render thread) has a pid no list holds, so every look-up of it
// read the list again, several times a frame: 20% of a CPU, and Minecraft
// waiting on the lock.
void refresh_owners() {
    const std::uint64_t now = std::gettime();
    if (gOwnersAt != 0 && now - gOwnersAt < 500) return;
    gOwnersAt = now;
    static std::ProcStatsEntry entries[256];
    std::uint64_t total = 0;
    const std::uint64_t n = std::proc_stats(entries, 256, &total);
    if (n == fail || n > 256) return;
    gOwnerCount = 0;
    for (std::uint64_t i = 0; i < n; ++i) gOwners[gOwnerCount++] = { entries[i].pid, entries[i].uid };
}

// -1: not known.
long uid_of(std::uint32_t pid) {
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < gOwnerCount; ++i) {
            if (gOwners[i].pid == pid) return gOwners[i].uid;
        }
        if (pass == 0) refresh_owners();
    }
    return -1;
}

void minimize_session(Session& s) {
    std::WindowInfo windows[64];
    const std::uint64_t count = fetch_windows(windows, 64);
    s.minimizedCount = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::WindowInfo& w = windows[i];
        if ((w.state & (std::WindowStateClosed | std::WindowStateMinimized)) != 0) continue;
        if (uid_of(w.ownerPID) != static_cast<long>(s.account.uid)) continue;
        std::compositor_control_window(w.id, std::WindowControlAction::Minimize);
        if (s.minimizedCount < 64) s.minimized[s.minimizedCount++] = w.id;
    }
}

void restore_session(Session& s) {
    for (int i = 0; i < s.minimizedCount; ++i) std::compositor_focus_window(s.minimized[i]);
    s.minimizedCount = 0;
}

// Who is signed in and whether the desktop is locked, for the compositor login
// starts after a crash of this one: it must neither sign anyone out nor open a
// locked desktop. /etc is root's and in memory, so it is gone with the boot.
#ifdef INSTANTOS_MLIBC
constexpr const char* kSessionFile = "/etc/desktop-session";
constexpr const char* kSessionFileNew = "/etc/desktop-session.new";

void save_sessions() {
    if (!gEnabled || gPhase == Phase::Setup) return;
    char text[512];
    int n = snprintf(text, sizeof(text), "phase=%s\nactive=%ld\n",
                     gPhase == Phase::Desktop ? "desktop" : gPhase == Phase::Lock ? "lock" : "signin",
                     gActive >= 0 ? static_cast<long>(gSessions[gActive].account.uid) : -1L);
    for (int i = 0; i < gSessionCount; ++i) {
        n += snprintf(text + n, sizeof(text) - n, "session=%lu\n", static_cast<unsigned long>(gSessions[i].account.uid));
    }
    const int fd = open(kSessionFileNew, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    const bool written = fd >= 0 && write(fd, text, static_cast<std::size_t>(n)) == n;
    if (fd >= 0) close(fd);
    // Never an old one: it could say "desktop" about a locked screen.
    if (!written || rename(kSessionFileNew, kSessionFile) != 0) unlink(kSessionFile);
}

// The sessions as the last compositor left them; false without its file.
bool load_sessions(Phase* phase) {
    char text[512] = {};
    const int fd = open(kSessionFile, O_RDONLY);
    if (fd < 0) return false;
    const long got = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (got <= 0) return false;
    long active = -1;
    *phase = Phase::SignIn;
    for (char* line = text; line && *line;) {
        char* next = strchr(line, '\n');
        if (next) *next++ = '\0';
        if (std::strcmp(line, "phase=desktop") == 0) *phase = Phase::Desktop;
        else if (std::strcmp(line, "phase=lock") == 0) *phase = Phase::Lock;
        else if (std::strncmp(line, "active=", 7) == 0) active = strtol(line + 7, nullptr, 10);
        else if (std::strncmp(line, "session=", 8) == 0 && gSessionCount < kMaxSessions) {
            const long uid = strtol(line + 8, nullptr, 10);
            ac_account account = {};
            if (ac_find_uid(static_cast<std::uint32_t>(uid), &account) == 0) {
                if (uid == active) gActive = gSessionCount;
                gSessions[gSessionCount] = {};
                gSessions[gSessionCount++].account = account;
            }
        }
        line = next;
    }
    if (gActive < 0) *phase = Phase::SignIn;
    return true;
}
#else
void save_sessions() {}
bool load_sessions(Phase*) { return false; }
#endif

void leave_greeter() {
    gPhase = Phase::Desktop;
    gPowerOpen = false;
    gOtherUser = false;
    clear_field(FPassword);
    clear_field(FOtherName);
    save_sessions();
    grab(false);
    changed();
}

void sign_in(const ac_account& account) {
    if (gActive >= 0 && gSessions[gActive].account.uid != account.uid) {
        minimize_session(gSessions[gActive]);   // switch user: the first one's windows wait
    }
    int s = session_of(account.uid);
    if (s < 0 && gSessionCount < kMaxSessions) {
        s = gSessionCount++;
        gSessions[s] = {};
        gSessions[s].account = account;
    }
    if (s < 0) return;
    gSessions[s].account = account;   // its name may have changed
    const bool switched = gActive != s;
    gActive = s;
    ui::set_apps_home(account.home);   // its ~/Apps for the taskbar's tiles
    if (switched) restore_session(gSessions[s]);
    gTries = 0;
    gWaitUntil = 0;
    gError[0] = '\0';
    gWallpaperChanged = true;
    load_display_settings();
    write_str("[greeter] signed in ");
    write_str(account.name);
    write_str("\n");
    leave_greeter();
    // An account made just now (the first start's form, or the installer's
    // account) gets the first-start cards (Welcome) on its first sign-in.
    if (gWelcomeFor[0] && std::strcmp(gWelcomeFor, account.name) == 0) {
        gWelcomeFor[0] = '\0';
        const char* const welcome[] = { "/bin/welcome", nullptr };
        if (spawn_in_session(welcome[0], welcome)) write_str("[greeter] opened the first-start cards\n");
    }
    // The live image's first sign-in opens the installer (once a boot).
    static bool offered = false;
    ac_status_info st = {};
    std::Stat installer = {};
    if (!offered && ac_status(&st) == 0 && (st.flags & AC_LIVE) && !st.forced_auto_login[0] &&
        std::stat("/Apps/Installer/installer.app", &installer) != fail) {
        offered = true;
        const char* const argv[] = { "/Apps/Installer/installer.app", nullptr };
        if (spawn_in_session(argv[0], argv)) write_str("[greeter] opened the installer\n");
    }
}

void enter(Phase phase) {
    if (!gEnabled) return;
    read_users();
    gPhase = phase;
    gPowerOpen = false;
    gOtherUser = false;
    gError[0] = '\0';
    gNotice = Notice::None;
    gReveal = false;
    clear_field(FPassword);
    gFocusField = phase == Phase::Setup ? FocusNext : FPassword;
    if (phase == Phase::Setup) gStep = Step::Welcome;
    // Locked: the form of the account that locked it. Signing in: the
    // accounts as cards when there is more than one.
    gChoosing = false;
    if (phase == Phase::Lock && gActive >= 0) {
        const int i = find_user(gSessions[gActive].account.uid);
        if (i >= 0) gSelected = i;
    } else if (phase == Phase::SignIn) {
        gChoosing = gUserCount > 1;
    }
    save_sessions();
    grab(true);
    changed();
}

// ---- actions --------------------------------------------------------------------

bool waiting() { return gWaitUntil > now_ms(); }

void try_sign_in() {
    if (waiting()) return;
    const ac_account* who = nullptr;
    ac_account other = {};
    if (gOtherUser) {
        if (ac_find_name(gFields[FOtherName].text, &other) != 0) {
            copy(gError, sizeof(gError), "There's no account with that name.");
            changed();
            return;
        }
        who = &other;
    } else {
        if (gSelected < 0 || gSelected >= gUserCount) return;
        who = &gUsers[gSelected];
    }
    const char* password = (who->flags & AC_NO_PASSWORD) ? "" : gFields[FPassword].text;
    if (ac_verify(who->name, password) == 0) {
        sign_in(*who);
        return;
    }
    clear_field(FPassword);
    ++gTries;
    gNotice = Notice::None;
    write_str("[greeter] wrong password for ");
    write_str(who->name);
    write_str("\n");
    if (gTries >= kMaxTries) {
        gWaitUntil = now_ms() + kWaitMs;
        gTries = 0;
        gError[0] = '\0';
    } else {
        copy(gError, sizeof(gError), "That password didn\xE2\x80\x99t work");
    }
    changed();
}

// An account picked from the cards: its form, empty.
void choose_account(int i) {
    if (i < 0 || i >= gUserCount) return;
    gSelected = i;
    gChoosing = false;
    gError[0] = '\0';
    gNotice = Notice::None;
    gReveal = false;
    clear_field(FPassword);
    gFocusField = FPassword;
    changed();
}

// Back to the cards (switch user, or Escape on a form).
void show_accounts() {
    gChoosing = true;
    gError[0] = '\0';
    gNotice = Notice::None;
    gReveal = false;
    gPowerOpen = false;
    clear_field(FPassword);
    changed();
}

// The setup's user name from the name: its first word, lower case.
void derive_user_name() {
    char out[32] = {};
    std::size_t n = 0;
    for (const char* c = gFields[FName].text; *c && *c != ' ' && n + 1 < sizeof(out); ++c) {
        char ch = *c;
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_') out[n++] = ch;
    }
    out[n] = '\0';
    set_field(FUser, out);
}

const char* step_name(Step step) {
    switch (step) {
    case Step::Welcome: return "welcome";
    case Step::Account: return "account";
    case Step::Root: return "root";
    case Step::Ready: return "ready";
    }
    return "";
}

void go(Step step) {
    gStep = step;
    gError[0] = '\0';
    gFocusField = step == Step::Account ? FName : step == Step::Root ? FRoot : FocusNext;
    write_str("[greeter] onboarding: ");
    write_str(step_name(step));
    write_str("\n");
    changed();
}

// 10b's Next: the form is checked (the account is made at Finish).
void account_next() {
    gError[0] = '\0';
    const char* name = gFields[FName].text;
    const char* user = gFields[FUser].text;
    bool okName = user[0] >= 'a' && user[0] <= 'z';
    for (const char* c = user; *c; ++c) {
        okName = okName && ((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_');
    }
    ac_account taken = {};
    if (!name[0]) {
        copy(gError, sizeof(gError), "Type your name.");
    } else if (!okName || std::strlen(user) > 31) {
        copy(gError, sizeof(gError), "Use 1-31 letters, numbers, - or _ for the user name, starting with a letter.");
    } else if (std::strcmp(user, "root") == 0 || ac_find_name(user, &taken) == 0) {
        copy(gError, sizeof(gError), "That user name is taken.");
    } else if (std::strcmp(gFields[FNew].text, gFields[FConfirm].text) != 0) {
        copy(gError, sizeof(gError), "The passwords don't match.");
    }
    if (gError[0]) {
        changed();
        return;
    }
    go(Step::Root);
}

// 10c's Finish: the account (an administrator), root's password (root
// stays off the sign-in screen), then 10d until the desktop is up.
void finish_onboarding() {
    gError[0] = '\0';
    const char* rootPassword = gSameAsAccount ? gFields[FNew].text : gFields[FRoot].text;
    if (gSameAsAccount && !gFields[FNew].text[0]) {
        copy(gError, sizeof(gError), "Your account has no password: type one for root.");
    } else if (!gSameAsAccount && !gFields[FRoot].text[0]) {
        copy(gError, sizeof(gError), "Type a password for root.");
    } else if (!gSameAsAccount && std::strcmp(gFields[FRoot].text, gFields[FRootConfirm].text) != 0) {
        copy(gError, sizeof(gError), "The passwords don't match.");
    }
    if (gError[0]) {
        changed();
        return;
    }
    const char* user = gFields[FUser].text;
    const int uid = ac_add(user, gFields[FName].text, gFields[FNew].text, AC_ADMIN | (gAutoLogin ? AC_AUTO_LOGIN : 0u));
    if (uid < 0) {
        copy(gError, sizeof(gError), uid == -17 ? "That user name is taken." : "The account couldn't be made.");
        changed();
        return;
    }
    write_str("[greeter] made the account ");
    write_str(user);
    write_str("\n");
    copy(gWelcomeFor, sizeof(gWelcomeFor), user);
    if (ac_set_password(0, "", rootPassword) == 0) {
        ac_set_flags(0, AC_HIDDEN, AC_HIDDEN);
        write_str("[greeter] set root's password\n");
    } else {
        write_str("[greeter] root's password could not be set\n");
    }
    clear_field(FNew);
    clear_field(FConfirm);
    clear_field(FRoot);
    clear_field(FRootConfirm);
    if (ac_find_name(user, &gReadyAccount) != 0) return;
    gReadyAt = now_ms();
    go(Step::Ready);
}

// The installer asked for the account already (Install Zandex, step 3) and
// left it in /config/first-account: name=, display=, password=, auto= lines.
// It becomes an administrator, root gets the same password (off the sign-in
// screen), and the file goes, so the password is on the disk only until the
// first start. True when the account was made.
bool take_installer_account() {
    constexpr const char* kPath = "/config/first-account";
    const std::FileHandle file = std::open(kPath, O_RDONLY);
    if (file == fail) return false;
    char text[512] = {};
    const std::uint64_t got = std::read(file, text, sizeof(text) - 1);
    std::close(file);
    std::unlink(kPath);
    if (got == fail || got == 0) return false;
    char name[32] = {}, display[64] = {}, password[128] = {};
    bool autoLogin = false;
    for (char* line = text; *line;) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const bool last = *end == '\0';
        *end = '\0';
        if (std::strncmp(line, "name=", 5) == 0) copy(name, sizeof(name), line + 5);
        else if (std::strncmp(line, "display=", 8) == 0) copy(display, sizeof(display), line + 8);
        else if (std::strncmp(line, "password=", 9) == 0) copy(password, sizeof(password), line + 9);
        else if (std::strncmp(line, "auto=", 5) == 0) autoLogin = line[5] == '1';
        if (last) break;
        line = end + 1;
    }
    bool ok = name[0] >= 'a' && name[0] <= 'z';
    for (const char* c = name; *c; ++c) {
        ok = ok && ((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_');
    }
    if (!ok || std::strcmp(name, "root") == 0 || !display[0] || !password[0]) {
        write_str("[greeter] the installer's account is not usable: first start asks\n");
        std::memset(password, 0, sizeof(password));
        std::memset(text, 0, sizeof(text));
        return false;
    }
    const int uid = ac_add(name, display, password, AC_ADMIN | (autoLogin ? AC_AUTO_LOGIN : 0u));
    if (uid >= 0 && ac_set_password(0, "", password) == 0) ac_set_flags(0, AC_HIDDEN, AC_HIDDEN);
    std::memset(password, 0, sizeof(password));
    std::memset(text, 0, sizeof(text));
    if (uid < 0) {
        write_str("[greeter] the installer's account could not be made: first start asks\n");
        return false;
    }
    write_str("[greeter] made the installer's account ");
    write_str(name);
    write_str("\n");
    copy(gWelcomeFor, sizeof(gWelcomeFor), name);
    return true;
}

void power_action(int what) {
    gPowerOpen = false;
    system_power(what == 0);
}

// ---- geometry ---------------------------------------------------------------------

int gW = 0, gH = 0;

// The lock and sign-in screens (Figma "Screens · Shell" 01 Lock screen,
// "Setup & sign-in" 10 Sign-in · Wrong password and 11 Choose user): drawn
// as the 1440x900 frames are, the clock kept to the top left, the form and
// the accounts to the bottom left, the status pill to the bottom right.
int bottom_shift() { return gH - 900; }

// The form: the account, the password row, then a box (the error, or what
// to do about a forgotten password) or the Caps Lock chip, then the links.
bool form_has_box() { return gError[0] != '\0' || waiting() || gNotice != Notice::None; }
bool form_needs_password() { return gSelected < gUserCount && !(gUsers[gSelected].flags & AC_NO_PASSWORD); }
int form_top() { return 560 + bottom_shift() - (form_has_box() ? 20 : 0); }
Rect form_field() { return { 96, form_top() + 64, 312, 40 }; }
Rect form_go() { const Rect f = form_field(); return { f.right() + 8, f.y, 40, 40 }; }
Rect form_eye() { const Rect f = form_field(); return { f.x + 276, f.y + 6, 28, 28 }; }
Rect form_sign_in() { return { 96, form_top() + 64, 360, 40 }; }   // an account without a password

// The box: its title, then its text wrapped to 336 px.
void box_text(char* title, std::size_t titleSize, char* body, std::size_t bodySize);
int wrap_text(ui::Canvas* canvas, const Rect& r, const char* text, const ui::Font& font, ui::Color color, int lineHeight);
int form_box_height() {
    char title[64], body[200];
    box_text(title, sizeof(title), body, sizeof(body));
    const int lines = body[0] ? wrap_text(nullptr, { 0, 0, 330, 0 }, body, ui::theme().fontSmall(), {}, 16) : 0;
    return 12 + 20 + (lines ? 6 + lines * 16 : 0) + 12;
}
Rect form_box() { const Rect f = form_field(); return { 96, f.bottom() + 14, 360, form_box_height() }; }
Rect form_caps() {
    const Rect f = form_field();
    return { 96, f.bottom() + 16, 28 + ui::theme().fontSmallMedium().width("Caps Lock is on") + 10, 24 };
}
int form_links_y() {
    if (!form_needs_password()) return form_sign_in().bottom() + 16;
    if (form_has_box()) return form_box().bottom() + 14;
    if (gCaps) return form_caps().bottom() + 16;
    return form_field().bottom() + 16;
}
Rect forgot_link() { return { 96, form_links_y(), ui::theme().fontMedium().width("Forgot password"), 32 }; }
bool recovery_shown() { return gTries > 0 || waiting() || gNotice == Notice::Recovery; }
Rect recovery_link() {
    const Rect f = forgot_link();
    return { f.right() + 16, f.y, ui::theme().fontMedium().width("Use recovery key"), 32 };
}

// Who's using it: the accounts as cards, 150 x 148, 12 apart.
constexpr int kUserCardW = 150, kUserCardH = 148, kUserCardPitch = 162;
Rect users_title() { return { 96, 500 + bottom_shift(), gW - 192, 24 }; }
Rect user_card(int i) { return { 96 + i * kUserCardPitch, 540 + bottom_shift(), kUserCardW, kUserCardH }; }

// The status pill: the network (its icon and name), then two buttons:
// switch user while a session is locked (accessibility otherwise), power.
const char* network_label() {
    if (gNetworkOnline) return "Ethernet";
    if (!gNetworkPresent) return "No network";
    if (!gNetworkLinkUp) return "Not connected";
    return "Connecting";
}
Rect status_pill() {
    const int netW = 22 + ui::theme().fontSmallMedium().width(network_label());
    const int w = 15 + netW + 8 + 36 + 8 + 36 + 5;
    return { gW - 32 - w, gH - 32 - 46, w, 46 };
}
Rect status_button(int i) {
    const Rect p = status_pill();
    return { p.right() - 5 - 36 - (1 - i) * 44, p.y + 5, 36, 36 };
}
Rect power_menu() { const Rect p = status_pill(); return { p.right() - 220, p.y - 8 - 96, 220, 96 }; }
Rect power_item(int i) { const Rect m = power_menu(); return { m.x + 6, m.y + 6 + i * 44, m.width - 12, 40 }; }

// Onboarding (10a-10d). The card of 10b and 10c: the steps pane at its
// left, the form at its right (pane-relative x kFormX, width kFormW).
constexpr int kCardW = 880, kCardH = 600, kPaneW = 300, kFormX = 348, kFormW = 484;
Rect ob_card() { return { (gW - kCardW) / 2, (gH - kCardH) / 2 > 12 ? (gH - kCardH) / 2 : 12, kCardW, kCardH }; }
Rect ob_at(int x, int y, int w, int h) { const Rect c = ob_card(); return { c.x + x, c.y + y, w, h }; }
// 10a's stack (mark, title, line, button, language), centred: its top.
constexpr int kWelcomeH = 72 + 22 + 56 + 6 + 26 + 40 + 44 + 26 + 18;
int welcome_top() { return (gH - kWelcomeH) / 2 - gH / 20; }
// 10a's button; the card's Back and Next (Finish).
Rect ob_start() { return { (gW - 200) / 2, welcome_top() + 72 + 22 + 56 + 6 + 26 + 40, 200, 44 }; }
Rect ob_back() { return ob_at(kFormX + kFormW - 296, 520, 140, 40); }
Rect ob_next() { return ob_at(kFormX + kFormW - 140, 520, 140, 40); }
// A field's box (its label 20 px above).
Rect ob_box(int field) {
    switch (field) {
    case FName: return ob_at(kFormX, 160, kFormW, 40);
    case FUser: return ob_at(kFormX, 236, kFormW, 40);
    case FNew: return ob_at(kFormX, 332, 234, 40);
    case FConfirm: return ob_at(kFormX + 250, 332, 234, 40);
    case FRoot: return ob_at(kFormX, 264, kFormW, 40);
    case FRootConfirm: return ob_at(kFormX, 340, kFormW, 40);
    }
    return {};
}
Rect ob_check() { return gStep == Step::Root ? ob_at(kFormX, 416, 360, 24) : ob_at(kFormX, 408, 400, 24); }

// Hits.
enum {
    HitNone = -1, HitCard = 1, HitField, HitButton, HitOther, HitBackToList, HitGo, HitEye, HitForgot, HitRecovery,
    HitSwitch, HitAccess,
    HitPower = 20, HitPowerItem = 30, HitUser = 100, HitSetupField = 200, HitSetupCheck = 300, HitSetupButton,
    HitSetupBack,
};

int hit_test(int x, int y) {
    if (gPhase == Phase::Setup) {
        if (gPowerOpen) {
            for (int i = 0; i < 2; ++i) {
                if (power_item(i).contains(x, y)) return HitPowerItem + i;
            }
        }
        if (status_button(1).contains(x, y)) return HitPower;
        if (gStep == Step::Welcome) return ob_start().contains(x, y) ? HitSetupButton : HitNone;
        if (gStep == Step::Ready) return HitNone;
        const int first = gStep == Step::Account ? FName : FRoot;
        const int last = gStep == Step::Account ? FConfirm : FRootConfirm;
        for (int f = first; f <= last; ++f) {
            if (ob_box(f).contains(x, y)) return HitSetupField + f;
        }
        if (ob_check().contains(x, y)) return HitSetupCheck;
        if (ob_back().contains(x, y)) return HitSetupBack;
        if (ob_next().contains(x, y)) return HitSetupButton;
        return HitNone;
    }
    // Lock and sign-in.
    if (gPowerOpen) {
        for (int i = 0; i < 2; ++i) {
            if (power_item(i).contains(x, y)) return HitPowerItem + i;
        }
    }
    if (status_button(1).contains(x, y)) return HitPower;
    if (status_button(0).contains(x, y)) return gActive >= 0 && gPhase == Phase::Lock ? HitSwitch : HitAccess;
    if (gChoosing) {
        for (int i = 0; i < gUserCount; ++i) {
            if (user_card(i).contains(x, y)) return HitUser + i;
        }
        return HitNone;
    }
    if (gUserCount == 0) return HitNone;
    if (!form_needs_password()) {
        if (form_sign_in().contains(x, y)) return HitButton;
    } else {
        if (form_eye().contains(x, y)) return HitEye;
        if (form_field().contains(x, y)) return HitField;
        if (form_go().contains(x, y)) return HitGo;
    }
    if (forgot_link().contains(x, y) && form_needs_password()) return HitForgot;
    if (recovery_shown() && form_needs_password() && recovery_link().contains(x, y)) return HitRecovery;
    return HitNone;
}

// ---- drawing ----------------------------------------------------------------------

ui::Color with_alpha(ui::Color c, std::uint8_t a) {
    c.a = a;
    return c;
}

void draw_text_field(ui::Canvas& canvas, const Rect& r, const Field& f, bool focused, bool error, bool disabled,
                     const char* placeholder) {
    const ui::Theme& t = ui::theme();
    canvas.fill_rounded(r, t.radius, disabled ? t.subtle : t.field);
    canvas.frame(r, error ? t.danger : focused ? t.accent : t.borderControl, error || focused ? 2 : 1, t.radius);
    const int textX = r.x + 12;
    int caretX = textX;
    if (f.secret) {
        // Dots, one a character (whole UTF-8 characters).
        int dots = 0;
        for (std::size_t i = 0; i < f.length; ++i) {
            if ((static_cast<unsigned char>(f.text[i]) & 0xC0) != 0x80) ++dots;
        }
        for (int i = 0; i < dots && textX + i * 12 + 8 < r.right() - 8; ++i) {
            canvas.fill_circle({ textX + 4 + i * 12, r.y + r.height / 2 }, 4, disabled ? t.textDisabled : t.text);
        }
        caretX = textX + dots * 12;
    } else {
        canvas.text({ textX, r.y, r.width - 24, r.height }, f.text, t.font(), disabled ? t.textDisabled : t.text);
        caretX = textX + t.font().width(f.text);
    }
    if (f.length == 0 && placeholder) {
        canvas.text({ textX, r.y, r.width - 24, r.height }, placeholder, t.font(), t.textDim);
    }
    if (focused && !disabled && caretX < r.right() - 8) canvas.fill({ caretX + 1, r.y + 10, 1, r.height - 20 }, t.accent);
}

void draw_button(ui::Canvas& canvas, const Rect& r, const char* label, bool primary, bool disabled, bool hover) {
    const ui::Theme& t = ui::theme();
    if (disabled) {
        canvas.fill_rounded(r, t.radius, t.subtle);
        canvas.text(r, label, t.fontMedium(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
    } else if (primary) {
        canvas.fill_rounded(r, t.radius, hover ? t.accentHover : t.accent);
        canvas.text(r, label, t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
    } else {
        canvas.fill_rounded(r, t.radius, hover ? t.subtle : t.window);
        canvas.frame(r, t.border, 1, t.radius);
        canvas.text(r, label, t.fontMedium(), t.text, ui::AlignCenter | ui::AlignMiddle);
    }
}

// The account's initials: the first letters of its first and last names
// ("Maya Chen": MC), else its name's first letter.
void initials_of(const ac_account* a, char* out) {
    out[0] = out[1] = out[2] = '\0';
    if (!a) return;
    const char* name = a->display_name[0] ? a->display_name : a->name;
    char first = 0, last = 0;
    bool start = true;
    for (const char* p = name; *p; ++p) {
        if (*p == ' ') {
            start = true;
            continue;
        }
        if (start && static_cast<unsigned char>(*p) < 0x80) {
            if (!first) first = *p;
            else last = *p;
        }
        start = false;
    }
    auto upper = [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; };
    if (!first) {
        out[0] = ac_initial(a);
        return;
    }
    out[0] = upper(first);
    if (last) out[1] = upper(last);
}

void draw_avatar(ui::Canvas& canvas, int cx, int cy, int radius, const ac_account* a, const ui::Font& font,
                 ui::Color fill) {
    const ui::Theme& t = ui::theme();
    canvas.fill_circle({ cx, cy }, radius, fill);
    if (a) {
        char letters[3];
        initials_of(a, letters);
        canvas.text({ cx - radius, cy - radius, radius * 2, radius * 2 }, letters, font,
                    t.color("accent/soft-text", t.accent), ui::AlignCenter | ui::AlignMiddle);
    } else if (gGuest.valid()) {
        canvas.image(gGuest, ui::Point { cx - gGuest.width() / 2, cy - gGuest.height() / 2 });
    }
}

void draw_card_shadow(ui::Canvas& canvas, const Rect& r) {
    const ui::Theme& t = ui::theme();
    for (int i = 1; i <= 6; ++i) {
        canvas.fill_rounded({ r.x - i * 2, r.y - i * 2 + 10, r.width + i * 4, r.height + i * 4 }, 16 + i * 2,
                            with_alpha(t.shadow, 6));
    }
}

// Text wrapped to r.width at spaces, a line every lineHeight px from r.y
// (drawn when there is a canvas); the number of lines.
int wrap_text(ui::Canvas* canvas, const Rect& r, const char* text, const ui::Font& font, ui::Color color, int lineHeight) {
    int lines = 0;
    const char* p = text;
    while (*p) {
        const char* lineEnd = p;
        const char* scan = p;
        while (*scan) {
            const char* wordEnd = scan;
            while (*wordEnd && *wordEnd != ' ') ++wordEnd;
            if (lineEnd != p && font.width(p, static_cast<std::size_t>(wordEnd - p)) > r.width) break;
            lineEnd = wordEnd;
            scan = *wordEnd ? wordEnd + 1 : wordEnd;
        }
        if (canvas) {
            char line[256];
            std::size_t n = static_cast<std::size_t>(lineEnd - p);
            if (n > sizeof(line) - 1) n = sizeof(line) - 1;
            std::memcpy(line, p, n);
            line[n] = '\0';
            canvas->text({ r.x, r.y + lines * lineHeight, r.width, lineHeight }, line, font, color);
        }
        ++lines;
        p = lineEnd;
        while (*p == ' ') ++p;
    }
    return lines;
}

void append_int(char* out, std::size_t size, int value) {
    char rev[12];
    int k = 0;
    unsigned v = value < 0 ? 0u : static_cast<unsigned>(value);
    do {
        rev[k++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while (v && k < 11);
    char digits[12];
    for (int i = 0; i < k; ++i) digits[i] = rev[k - 1 - i];
    digits[k] = '\0';
    append(out, size, digits);
}

// The box under the password: the wait after too many tries, a notice
// (forgot password, recovery key) or the wrong password with the tries left.
void box_text(char* title, std::size_t titleSize, char* body, std::size_t bodySize) {
    title[0] = body[0] = '\0';
    if (waiting()) {
        copy(title, titleSize, "Too many tries");
        copy(body, bodySize, "Try again in ");
        append_int(body, bodySize, static_cast<int>((gWaitUntil - now_ms() + 999) / 1000));
        append(body, bodySize, " seconds.");
        return;
    }
    if (gNotice == Notice::Forgot) {
        copy(title, titleSize, "Forgot your password?");
        copy(body, bodySize, "Someone with an administrator account can set a new one in Settings \xE2\x80\xBA Accounts.");
        return;
    }
    if (gNotice == Notice::Recovery) {
        copy(title, titleSize, "No recovery key");
        copy(body, bodySize, "This account has no recovery key. Someone with an administrator account can set a new "
                             "password in Settings \xE2\x80\xBA Accounts.");
        return;
    }
    if (gError[0]) {
        copy(title, titleSize, gError);
        const int left = kMaxTries - gTries;
        append_int(body, bodySize, left);
        append(body, bodySize, left == 1 ? " try left before a 1-minute wait. " : " tries left before a 1-minute wait. ");
        append(body, bodySize, "Check Caps Lock and keyboard layout (US).");
    }
}

// The status pill, bottom right: the network, then switch user (a locked
// session) or accessibility, then power and its menu.
void draw_status(ui::Canvas& canvas, bool) {
    const ui::Theme& t = ui::theme();
    const Rect p = status_pill();
    canvas.fill_rounded(p, 12, t.color("overlay/bg", t.window));
    canvas.frame(p, t.color("overlay/border", t.border), 1, 12);
    const ui::Color strong = t.color("text/strong", t.text);
    const ui::Image& net = gNetworkOnline ? gNetwork : gNetworkOff;
    if (net.valid()) canvas.image(net, ui::Point { p.x + 15, p.y + 15 });
    canvas.text({ p.x + 37, p.y + 15, 200, 16 }, network_label(), t.fontSmallMedium(), strong);
    const bool locked = gActive >= 0 && gPhase == Phase::Lock;
    const ui::Image* icons[2] = { locked ? &gSwitchUser : &gAccess, &gPower };
    const int hits[2] = { locked ? HitSwitch : HitAccess, HitPower };
    for (int i = 0; i < 2; ++i) {
        const Rect b = status_button(i);
        const bool open = i == 1 && gPowerOpen;
        if (open || gHover == hits[i]) canvas.fill_rounded(b, 8, open ? t.accentSoft : t.subtle);
        if (icons[i]->valid()) canvas.image(*icons[i], ui::Point { b.x + 10, b.y + 10 });
    }
    if (gPowerOpen) {
        const Rect m = power_menu();
        canvas.fill_rounded(m, t.cardRadius, t.color("overlay/bg", t.window));
        canvas.frame(m, t.color("overlay/border", t.border), 1, t.cardRadius);
        const char* labels[2] = { "Restart", "Shut down" };
        const ui::Image* images[2] = { &gRestart, &gPower };
        for (int i = 0; i < 2; ++i) {
            const Rect it = power_item(i);
            if (gHover == HitPowerItem + i) canvas.fill_rounded(it, t.rowRadius, t.subtle);
            if (images[i]->valid()) {
                canvas.image(*images[i], ui::Point { it.x + 12, it.y + (it.height - images[i]->height()) / 2 });
            }
            canvas.text({ it.x + 40, it.y, it.width - 48, it.height }, labels[i], t.font(), t.text);
        }
    }
}

void date_text(char* out, std::size_t size);

// The time in JetBrains Mono Medium 112 at -4% tracking (each figure 4.48 px
// closer), the date under it in Inter SemiBold 18, top left.
void draw_top(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    // Local time, as Settings › Date & time says.
    char clock[16] = {};
    std::tz::clock_text(clock, sizeof(clock), std::tz::local_now(), false);
    const ui::Font& big = gClockFont.valid() ? gClockFont : title();
    canvas.text({ 96, 96, 480, 120 }, clock, big, t.text, ui::AlignLeft | ui::AlignMiddle, -4.48f);
    char date[48];
    date_text(date, sizeof(date));
    canvas.text({ 96, 220, gW - 192, 24 }, date, semi18(), t.color("text/strong", t.text), ui::AlignLeft | ui::AlignMiddle,
                -0.27f);
}

// Weekday, day month: "Friday 27 November".
void date_text(char* out, std::size_t size) {
    std::int64_t days = std::tz::local_now() / 86400;
    static const char* const kDays[] = { "Thursday", "Friday", "Saturday", "Sunday", "Monday", "Tuesday", "Wednesday" };
    static const char* const kMonths[] = { "January", "February", "March", "April", "May", "June", "July",
                                           "August", "September", "October", "November", "December" };
    const char* weekday = kDays[days % 7];
    days += 719468;
    const std::int64_t era = days / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const int day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    copy(out, size, weekday);
    append(out, size, " ");
    append_int(out, size, day);
    append(out, size, " ");
    append(out, size, kMonths[month - 1]);
}

// The password field: white, its 2 px ring in the accent (the danger after
// a wrong password), bullets in Inter Medium 13, an ink caret, the eye that
// shows the password; the arrow button beside it.
void draw_password_field(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const Rect f = form_field();
    const bool wait = waiting();
    const bool error = gError[0] != '\0' && !wait;
    canvas.fill_rounded(f, t.radius, wait ? t.subtle : t.field);
    if (wait) canvas.frame(f, t.borderControl, 1, t.radius);
    else canvas.frame(f, error ? t.danger : t.accent, 2, t.radius);
    const Field& field = gFields[FPassword];
    const Rect textRect = { f.x + 16, f.y, f.width - 16 - 44, f.height };
    int caretX = f.x + 13;
    if (field.length == 0) {
        canvas.text({ f.x + 13, f.y, f.width - 60, f.height }, "Enter your password", t.font(), t.textDim);
    } else if (gReveal) {
        canvas.text(textRect, field.text, t.fontMedium(), t.text);
        caretX = textRect.x + t.fontMedium().width(field.text);
    } else {
        char dots[3 * 64 + 1];
        std::size_t n = 0;
        for (std::size_t i = 0; i < field.length && n + 3 < sizeof(dots); ++i) {
            if ((static_cast<unsigned char>(field.text[i]) & 0xC0) == 0x80) continue;
            dots[n++] = '\xE2';
            dots[n++] = '\x80';
            dots[n++] = '\xA2';
        }
        dots[n] = '\0';
        canvas.text(textRect, dots, t.fontMedium(), t.text);
        caretX = textRect.x + t.fontMedium().width(dots);
    }
    if (!wait && !error && caretX < f.right() - 44) canvas.fill({ caretX + 2, f.y + 11, 2, 18 }, t.text);
    const Rect eye = form_eye();
    if (gHover == HitEye) canvas.fill_rounded(eye, 6, t.subtle);
    const ui::Image& eyeIcon = gReveal && gEyeOff.valid() ? gEyeOff : gEye;
    if (eyeIcon.valid()) canvas.image(eyeIcon, ui::Point { eye.x + 6, eye.y + 6 });
    const Rect go = form_go();
    canvas.fill_rounded(go, t.radius, wait ? t.subtle : gHover == HitGo ? t.accentHover : t.accent);
    if (gGo.valid()) canvas.image(gGo, ui::Point { go.x + 12, go.y + 12 });
}

// A link: Inter Medium 13 in the deep accent, a soft fill under the pointer.
void draw_link(ui::Canvas& canvas, const Rect& r, const char* label, bool hover) {
    const ui::Theme& t = ui::theme();
    if (hover) canvas.fill_rounded({ r.x - 8, r.y, r.width + 16, r.height }, t.radius, t.subtle);
    canvas.text({ r.x, r.y + 8, r.width + 4, 16 }, label, t.fontMedium(), t.color("accent/soft-text", t.accent));
}

// The account, its password and what goes with it (Figma 01, 10).
void draw_form(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    if (gUserCount == 0) {
        canvas.text({ 96, form_top(), gW - 192, 24 }, "There are no accounts to sign in to.", t.font(), t.textDim);
        return;
    }
    const ac_account& u = gUsers[gSelected];
    const int top = form_top();
    draw_avatar(canvas, 96 + 24, top + 24, 24, &u, t.fontTitle(), t.accentSoft);
    canvas.text({ 156, top + 3, gW - 252, 24 }, u.display_name[0] ? u.display_name : u.name, semi18(), t.text,
                ui::AlignLeft | ui::AlignMiddle, -0.27f);
    char sub[96] = {};
    copy(sub, sizeof(sub), u.name);
    append(sub, sizeof(sub), " \xC2\xB7 this PC");
    canvas.text({ 156, top + 29, gW - 252, 16 }, sub, t.fontSmall(), t.textDim);
    if (!form_needs_password()) {
        draw_button(canvas, form_sign_in(), "Sign in", true, false, gHover == HitButton);
        ac_status_info st = {};
        ac_status(&st);
        if (st.flags & AC_LIVE) {
            canvas.text({ 96, form_links_y(), 360, 16 }, "Changes last until you restart. Install Zandex to keep them.",
                        t.fontSmall(), t.textDim);
        }
        return;
    }
    draw_password_field(canvas);
    if (form_has_box()) {
        const Rect b = form_box();
        const bool info = !waiting() && gNotice != Notice::None;
        const ui::Color fg = info ? t.info : t.danger;
        canvas.fill_rounded(b, 8, info ? t.infoSoft : t.dangerSoft);
        const ui::Image& mark = info ? gNoticeIcon : gErrorIcon;
        if (mark.valid()) canvas.image(mark, ui::Point { b.x + 12, b.y + 14 });
        char title[64], body[200];
        box_text(title, sizeof(title), body, sizeof(body));
        canvas.text({ b.x + 34, b.y + 12, b.width - 46, 20 }, title, semi13(), fg);
        if (body[0]) wrap_text(&canvas, { b.x + 12, b.y + 38, 330, 16 }, body, t.fontSmall(), fg, 16);
    } else if (gCaps) {
        const Rect c = form_caps();
        canvas.fill_rounded(c, 4, t.warningSoft);
        if (gCapsAlert.valid()) canvas.image(gCapsAlert, ui::Point { c.x + 8, c.y + 5 });
        canvas.text({ c.x + 28, c.y + 4, c.width - 32, 16 }, "Caps Lock is on", t.fontSmallMedium(), t.warning);
    }
    draw_link(canvas, forgot_link(), "Forgot password", gHover == HitForgot);
    if (recovery_shown()) draw_link(canvas, recovery_link(), "Use recovery key", gHover == HitRecovery);
}

// Who's using this PC: a card for each account (Figma 11).
void draw_choose(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    // The device's name (Settings: Home, Rename), "zandex" until renamed.
    char host[64] = {};
    if (is_get("device.name", host, sizeof(host)) <= 0 || !host[0]) copy(host, sizeof(host), "zandex");
    char heading[120] = "Who\xE2\x80\x99s using ";
    append(heading, sizeof(heading), host);
    append(heading, sizeof(heading), "?");
    canvas.text(users_title(), heading, semi18(), t.text, ui::AlignLeft | ui::AlignMiddle, -0.27f);
    for (int i = 0; i < gUserCount; ++i) {
        const Rect c = user_card(i);
        if (c.right() > gW - 32) break;
        const ac_account& u = gUsers[i];
        const bool on = i == gSelected;
        const bool hover = gHover == HitUser + i;
        canvas.fill_rounded(c, 14, on ? t.selection : hover ? t.subtle : t.color("overlay/bg", t.window));
        canvas.frame(c, on ? t.accent : t.color("overlay/border", t.border), on ? 2 : 1, 14);
        const bool noPassword = (u.flags & AC_NO_PASSWORD) != 0;
        const bool guest = std::strcmp(u.name, "guest") == 0 || std::strcmp(u.name, "live") == 0;
        draw_avatar(canvas, c.x + 75, c.y + 18 + 28, 28, guest ? nullptr : &u, semi18(), guest ? t.subtle : t.accentSoft);
        canvas.text({ c.x + 8, c.y + 84, c.width - 16, 20 }, u.display_name[0] ? u.display_name : u.name, semi13(), t.text,
                    ui::AlignCenter | ui::AlignMiddle);
        const int session = session_of(u.uid);
        const char* what = session >= 0 ? (gPhase == Phase::Lock && session == gActive ? "Signed in \xC2\xB7 locked" : "Signed in")
                           : noPassword        ? "No password"
                           : (u.flags & AC_ADMIN) ? "Administrator"
                                                  : "Standard user";
        canvas.text({ c.x + 8, c.y + 114, c.width - 16, 16 }, what, t.fontSmall(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
    }
}

// The mark on its accent tile, `size` square (glyph 20, 24 or 40 px).
void draw_mark(ui::Canvas& canvas, int x, int y, int size) {
    const ui::Theme& t = ui::theme();
    canvas.fill_rounded({ x, y, size, size }, size * 10 / 36, t.accent);
    const ui::Image& glyph = size >= 64 ? gMarkBig : size >= 40 ? gMarkMid : gMark;
    if (glyph.valid()) canvas.image(glyph, ui::Point { x + (size - glyph.width()) / 2, y + (size - glyph.height()) / 2 });
}

void draw_field(ui::Canvas& canvas, int field, const char* label) {
    const ui::Theme& t = ui::theme();
    const Rect box = ob_box(field);
    canvas.text({ box.x, box.y - 20, box.width, 18 }, label, t.fontSmallMedium(), t.text);
    const bool off = field == FRoot || field == FRootConfirm ? gSameAsAccount : false;
    draw_text_field(canvas, box, gFields[field], gFocusField == field && !off, false, off, nullptr);
}

void draw_check(ui::Canvas& canvas, const Rect& r, bool on, bool focused, const char* label) {
    const ui::Theme& t = ui::theme();
    const Rect box = { r.x, r.y + 2, 20, 20 };
    canvas.fill_rounded(box, 6, on ? t.accent : t.window);
    if (!on) canvas.frame(box, t.borderControl, 1, 6);
    else canvas.text(box, "\xE2\x9C\x93", t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
    canvas.text({ r.x + 30, r.y, r.width - 30, r.height }, label, t.font(), t.text);
    if (focused) canvas.frame(box.inset(-4), t.focus, 2, 10);
}

// 10a: the welcome, over the wallpaper.
void draw_welcome(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const int y = welcome_top();
    draw_mark(canvas, (gW - 72) / 2, y, 72);
    const ui::Font& hero = gHeroFont.valid() ? gHeroFont : title();
    const ui::Font& lead = gLeadFont.valid() ? gLeadFont : t.font();
    canvas.text({ 0, y + 72 + 22, gW, 56 }, "Welcome to Zandex", hero, t.text, ui::AlignCenter | ui::AlignMiddle);
    canvas.text({ 0, y + 72 + 22 + 56 + 6, gW, 26 }, "Let's get this PC ready for you. It takes about a minute.", lead,
                t.text, ui::AlignCenter | ui::AlignMiddle);
    const Rect b = ob_start();
    draw_button(canvas, b, "Get started", true, false, gHover == HitSetupButton);
    canvas.text({ 0, b.bottom() + 26, gW, 18 }, "English (United States) \xC2\xB7 US keyboard", t.fontSmall(), t.text,
                ui::AlignCenter | ui::AlignMiddle);
}

// 10b and 10c: the card with the steps.
void draw_steps_card(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const Rect c = ob_card();
    draw_card_shadow(canvas, c);
    canvas.fill_rounded(c, 16, t.window);
    // The steps pane: the card's left, its corners the card's.
    ui::Canvas pane = canvas.clipped({ c.x, c.y, kPaneW, c.height });
    pane.fill_rounded(c, 16, t.accentSoft);
    canvas.frame(c, t.border, 1, 16);
    draw_mark(canvas, c.x + 32, c.y + 32, 44);
    canvas.text({ c.x + 32, c.y + 98, 236, 22 }, "Set up Zandex", t.fontTitle(), t.text);
    const char* steps[3] = { "Welcome", "Your account", "Root password" };
    const int now = gStep == Step::Account ? 1 : 2;
    for (int i = 0; i < 3; ++i) {
        const int y = c.y + 152 + i * 48;
        const Rect dot = { c.x + 32, y, 28, 28 };
        const bool done = i < now, current = i == now;
        if (done || current) {
            canvas.fill_circle({ dot.x + 14, dot.y + 14 }, 14, t.accent);
            const char number[2] = { static_cast<char>('1' + i), '\0' };
            canvas.text(dot, done ? "\xE2\x9C\x93" : number, t.fontMedium(), t.accentText, ui::AlignCenter | ui::AlignMiddle);
        } else {
            canvas.frame(dot, t.borderControl, 1, 14);
            const char number[2] = { static_cast<char>('1' + i), '\0' };
            canvas.text(dot, number, t.fontMedium(), t.textDim, ui::AlignCenter | ui::AlignMiddle);
        }
        canvas.text({ c.x + 72, y, 210, 28 }, steps[i], current ? t.fontTitle() : t.fontMedium(),
                    done || current ? t.text : t.textDim);
    }
    canvas.text({ c.x + 32, c.y + 520, 236, 18 }, "You can change all of this later", t.fontSmall(), t.textDim);
    canvas.text({ c.x + 32, c.y + 538, 236, 18 }, "in Settings \xE2\x80\xBA Accounts.", t.fontSmall(), t.textDim);

    const int fx = c.x + kFormX;
    if (gStep == Step::Account) {
        canvas.text({ fx, c.y + 44, kFormW, 36 }, "Make your account", title(), t.text);
        canvas.text({ fx, c.y + 88, kFormW, 20 }, "It's the one you'll sign in with every day. Your files go in", t.font(),
                    t.textDim);
        canvas.text({ fx, c.y + 108, kFormW, 20 }, "its own folder.", t.font(), t.textDim);
        draw_field(canvas, FName, "Your name");
        draw_field(canvas, FUser, "User name");
        char hint[160] = "Made from your name. Your files go in /Users/";
        append(hint, sizeof(hint), gFields[FUser].length ? gFields[FUser].text : "name");
        append(hint, sizeof(hint), ".");
        canvas.text({ fx, c.y + 282, kFormW, 18 }, hint, t.fontSmall(), t.textDim);
        draw_field(canvas, FNew, "Password");
        draw_field(canvas, FConfirm, "Confirm password");
        canvas.text({ fx, c.y + 378, kFormW, 18 }, "Leave both empty to sign in without a password.", t.fontSmall(),
                    t.textDim);
        draw_check(canvas, ob_check(), gAutoLogin, gFocusField == FocusCheck, "Sign me in automatically when the PC starts");
    } else {
        canvas.text({ fx, c.y + 44, kFormW, 36 }, "Set the root password", title(), t.text);
        canvas.text({ fx, c.y + 88, kFormW, 20 }, "root is the system's own account. Its password opens system", t.font(),
                    t.textDim);
        canvas.text({ fx, c.y + 108, kFormW, 20 }, "files and other people's files (su in the Terminal).", t.font(),
                    t.textDim);
        const Rect note = { fx, c.y + 148, kFormW, 64 };
        canvas.fill_rounded(note, 8, t.infoSoft);
        canvas.fill_circle({ note.x + 28, note.y + 32 }, 12, t.info);
        canvas.text({ note.x + 16, note.y + 20, 24, 24 }, "i", t.fontMedium(), t.window, ui::AlignCenter | ui::AlignMiddle);
        char line[160] = "Your account, ";
        append(line, sizeof(line), gFields[FUser].text);
        append(line, sizeof(line), ", is an administrator: it changes");
        canvas.text({ note.x + 52, note.y + 12, note.width - 64, 20 }, line, t.font(), t.text);
        canvas.text({ note.x + 52, note.y + 32, note.width - 64, 20 }, "settings. System files need root's password.",
                    t.font(), t.text);
        draw_field(canvas, FRoot, "Root password");
        draw_field(canvas, FRootConfirm, "Confirm password");
        canvas.text({ fx, c.y + 386, kFormW, 18 }, "Keep it somewhere safe. It can't be recovered, only reset by reinstalling.",
                    t.fontSmall(), t.textDim);
        draw_check(canvas, ob_check(), gSameAsAccount, gFocusField == FocusRootCheck, "Use my account's password");
    }
    if (gError[0]) {
        if (gAlert.valid()) canvas.image(gAlert, ui::Point { fx, c.y + 461 });
        canvas.text({ fx + 22, c.y + 460, kFormW - 22, 18 }, gError, t.fontSmall(), t.danger);
    }
    draw_button(canvas, ob_back(), "Back", false, false, gHover == HitSetupBack);
    draw_button(canvas, ob_next(), gStep == Step::Account ? "Next" : "Finish", true, false, gHover == HitSetupButton);
    if (gFocusField == FocusBack) canvas.frame(ob_back().inset(-4), t.focus, 2, t.radius + 4);
    if (gFocusField == FocusNext) canvas.frame(ob_next().inset(-4), t.focus, 2, t.radius + 4);
}

// 10d: "Hi, NAME" while the desktop starts.
void draw_ready(ui::Canvas& canvas) {
    const ui::Theme& t = ui::theme();
    const int y = gH * 340 / 1000;
    draw_avatar(canvas, gW / 2, y + 44, 44, &gReadyAccount, title(), t.accentSoft);
    char hi[96] = "Hi, ";
    char first[64] = {};
    std::size_t n = 0;
    for (const char* c = gReadyAccount.display_name; *c && *c != ' ' && n + 1 < sizeof(first); ++c) first[n++] = *c;
    append(hi, sizeof(hi), first);
    canvas.text({ 0, y + 108, gW, 52 }, hi, gHeroFont.valid() ? gHeroFont : title(), t.text, ui::AlignCenter | ui::AlignMiddle);
    canvas.text({ 0, y + 168, gW, 24 }, "Getting your desktop ready\xE2\x80\xA6", gLeadFont.valid() ? gLeadFont : t.font(),
                t.text, ui::AlignCenter | ui::AlignMiddle);
    const Rect bar = { (gW - 220) / 2, y + 230, 220, 4 };
    canvas.fill_rounded(bar, 2, with_alpha(t.text, 30));
    const std::uint64_t elapsed = now_ms() - gReadyAt;
    const int filled = static_cast<int>(220 * (elapsed > 1500 ? 1500 : elapsed) / 1500);
    if (filled > 0) canvas.fill_rounded({ bar.x, bar.y, filled, 4 }, 2, t.accent);
}

void draw_setup(ui::Canvas& canvas) {
    switch (gStep) {
    case Step::Welcome: draw_welcome(canvas); break;
    case Step::Account:
    case Step::Root: draw_steps_card(canvas); break;
    case Step::Ready: draw_ready(canvas); return;
    }
    draw_status(canvas, true);
}

// ---- keys -----------------------------------------------------------------------------

void type_into(int id, const char* text) {
    Field& f = gFields[id];
    for (const char* c = text; *c && f.length + 1 < sizeof(f.text); ++c) f.text[f.length++] = *c;
    f.text[f.length] = '\0';
    if (id == FName && !gUserEdited) derive_user_name();
    if (id == FUser) gUserEdited = true;
}

void backspace(int id, bool word) {
    Field& f = gFields[id];
    if (word) {
        clear_field(id);
    } else if (f.length) {
        --f.length;
        while (f.length && (static_cast<unsigned char>(f.text[f.length]) & 0xC0) == 0x80) --f.length;
        f.text[f.length] = '\0';
    }
    if (id == FName && !gUserEdited) derive_user_name();
    if (id == FUser) gUserEdited = gFields[FUser].length > 0;
}

void setup_key(const std::KeyEvent& key, bool ctrl, bool shift) {
    const std::uint16_t k = key.keycode;
    const bool enter = k == std::KeyEnter || k == std::KeypadEnter;
    if (gStep == Step::Ready) return;
    if (gStep == Step::Welcome) {
        if (enter || k == std::KeySpace) go(Step::Account);
        return;
    }
    // The focus order of the card: its fields, the check box, Back, Next.
    const bool account = gStep == Step::Account;
    int order[8];
    int count = 0;
    if (account) {
        const int fields[5] = { FName, FUser, FNew, FConfirm, FocusCheck };
        for (const int f : fields) order[count++] = f;
    } else {
        if (!gSameAsAccount) {
            order[count++] = FRoot;
            order[count++] = FRootConfirm;
        }
        order[count++] = FocusRootCheck;
    }
    order[count++] = FocusBack;
    order[count++] = FocusNext;
    int at = 0;
    for (int i = 0; i < count; ++i) {
        if (order[i] == gFocusField) at = i;
    }
    const bool onCheck = gFocusField == FocusCheck || gFocusField == FocusRootCheck;
    if (k == std::KeyEscape) {
        go(account ? Step::Welcome : Step::Account);
    } else if (k == std::KeyTab) {
        gFocusField = order[(at + (shift ? count - 1 : 1)) % count];
    } else if (enter) {
        if (onCheck || gFocusField == FocusNext || gFocusField == FConfirm || gFocusField == FRootConfirm) {
            if (account) account_next();
            else finish_onboarding();
        } else if (gFocusField == FocusBack) {
            go(account ? Step::Welcome : Step::Account);
        } else {
            gFocusField = order[at + 1 < count ? at + 1 : at];
        }
    } else if (k == std::KeySpace && onCheck) {
        if (account) gAutoLogin = !gAutoLogin;
        else gSameAsAccount = !gSameAsAccount;
    } else if (k == std::KeyBackspace && gFocusField < FCount) {
        backspace(gFocusField, ctrl);
        gError[0] = '\0';
    } else if (!ctrl && key.text[0] && gFocusField < FCount) {
        char text[sizeof(key.text) + 1] = {};
        std::memcpy(text, key.text, sizeof(key.text));
        type_into(gFocusField, text);
        gError[0] = '\0';
    }
}

}  // namespace

// ---- the compositor's calls --------------------------------------------------------------

void account_initials(const ac_account* account, char* out) { initials_of(account, out); }

void greeter_start(bool enabled, bool recovered, std::uint32_t width, std::uint32_t height) {
    gEnabled = enabled;
    gW = static_cast<int>(width);
    gH = static_cast<int>(height);
    gFields[FPassword].secret = gFields[FNew].secret = gFields[FConfirm].secret = true;
    gFields[FRoot].secret = gFields[FRootConfirm].secret = true;
    if (!enabled) return;
    load_assets();
    ac_status_info st = {};
    ac_status(&st);
    read_users();
    if (recovered && !(st.flags & AC_NEEDS_SETUP)) {
        // Without the file nobody is let in unasked, automatic sign-in or not.
        Phase phase = Phase::SignIn;
        const bool known = load_sessions(&phase);
        if (gActive >= 0) {
            ui::set_apps_home(gSessions[gActive].account.home);
            gWallpaperChanged = true;
            load_display_settings();
        }
        write_str("[greeter] after a crash: ");
        write_str(!known ? "sign-in (no session file)" : phase == Phase::Desktop ? "desktop, signed in "
                  : phase == Phase::Lock ? "locked" : "sign-in");
        if (phase == Phase::Desktop) {
            write_str(gSessions[gActive].account.name);
            leave_greeter();
        } else {
            enter(phase);
        }
        write_str("\n");
        return;
    }
    ac_account account = {};
    if (st.forced_auto_login[0] && ac_find_name(st.forced_auto_login, &account) == 0) {
        write_str("[greeter] signing in ");
        write_str(account.name);
        write_str(" (set by the test)\n");
        sign_in(account);
        return;
    }
    if ((st.flags & AC_NEEDS_SETUP) && take_installer_account()) {
        read_users();
        ac_status(&st);
    }
    if (st.flags & AC_NEEDS_SETUP) {
        write_str("[greeter] first start: make an account\n");
        enter(Phase::Setup);
        write_str("[greeter] onboarding: welcome\n");
        return;
    }
    for (int i = 0; i < gUserCount; ++i) {
        if (gUsers[i].flags & AC_AUTO_LOGIN) {
            sign_in(gUsers[i]);
            return;
        }
    }
    write_str("[greeter] sign-in\n");
    enter(Phase::SignIn);
}

namespace {
std::Handle gTickQueue = fail;

// Wakes the compositor's loop each second while a screen is up (the lock
// screen's clock, the wait after wrong passwords).
void tick_loop(void*) {
    for (;;) {
        std::sleep(1000);
        if ((greeter_active() || overlays_ticking()) && gTickQueue != fail) {
            std::IPCMessage wake = {};
            std::queue_send(gTickQueue, &wake, false);
        }
    }
}
}  // namespace

void start_greeter_ticker(std::Handle wakeQueue) {
    if (!gEnabled) return;
    gTickQueue = wakeQueue;
#ifdef INSTANTOS_MLIBC
    pthread_t thread;
    if (pthread_create(&thread, nullptr, [](void*) -> void* { tick_loop(nullptr); return nullptr; }, nullptr) != 0) {
        write_str("[greeter] ticker thread failed\n");
    }
#else
    if (std::thread_create(tick_loop) == fail) {
        write_str("[greeter] ticker thread failed\n");
    }
#endif
}

bool greeter_enabled() { return gEnabled; }

void greeter_theme_changed() {
    gAssets = false;   // its icons in the new colours (made when next drawn)
    ++gGeneration;
}

namespace {
// Wakes the event loop when a setting changes (the theme's key among them).
std::Handle gSettingsWakeQueue = fail;
void settings_watch_loop(void*) {
    for (;;) {
        const std::int32_t seen = is_sequence();
        const std::uint64_t asked = std::gettime();
        is_wait(seen, 60000);
        if (is_sequence() != seen && gSettingsWakeQueue != fail) {
            std::IPCMessage wake = {};
            std::queue_send(gSettingsWakeQueue, &wake, false);
        }
        // is_wait can come back at once (no settings service yet, the word
        // moving while settings are written, an interruption): never spin,
        // which starved the compositor on one CPU (boot hung on its fade,
        // the input queue filled), and never flood the event queue.
        if (std::gettime() - asked < 5) std::sleep(20);
    }
}
}  // namespace

void start_settings_watch(std::Handle wakeQueue) {
    gSettingsWakeQueue = wakeQueue;
#ifdef INSTANTOS_MLIBC
    pthread_t thread;
    if (pthread_create(&thread, nullptr, [](void*) -> void* { settings_watch_loop(nullptr); return nullptr; }, nullptr) != 0) {
        write_str("[graphics.compositor] settings watch thread failed\n");
    }
#else
    if (std::thread_create(settings_watch_loop) == fail) {
        write_str("[graphics.compositor] settings watch thread failed\n");
    }
#endif
}

const char* session_home() {
    const ac_account* a = session_account();
    return a && a->home[0] == '/' ? a->home : nullptr;
}
bool greeter_active() { return gEnabled && gPhase != Phase::Desktop; }
std::uint64_t greeter_generation() { return gGeneration; }

bool greeter_take_wallpaper() {
    const bool was = gWallpaperChanged;
    gWallpaperChanged = false;
    return was;
}

void greeter_tick() {
    if (!greeter_active()) return;
    // 10d: its bar, then the desktop.
    if (gPhase == Phase::Setup && gStep == Step::Ready) {
        changed();
        if (now_ms() - gReadyAt >= 1500) {
            gStep = Step::Welcome;
            sign_in(gReadyAccount);
            return;
        }
    }
    const std::uint64_t s = _syscall_impl(static_cast<std::uint64_t>(std::Syscall::GetUnixTimeNs), 0, 0, 0) / 1000000000ull;
    const int minute = static_cast<int>(s / 60);
    if (minute != gLastMinute) {
        gLastMinute = minute;
        changed();
    }
    if (gWaitUntil) {
        const int left = waiting() ? static_cast<int>((gWaitUntil - now_ms()) / 1000) : -1;
        if (left != gLastWaitShown) {
            gLastWaitShown = left;
            if (left < 0) gWaitUntil = 0;
            changed();
        }
    }
}

void session_lock() {
    if (!gEnabled || gActive < 0) return;
#ifdef ZANDEX_HOSTED
    hosted_lock();
    return;
#endif
    write_str("[greeter] locked\n");
    enter(Phase::Lock);
}

void session_switch_user() {
    if (!gEnabled) return;
#ifdef ZANDEX_HOSTED
    hosted_lock();
    return;
#endif
    enter(Phase::SignIn);
    // Someone else, if there is anyone.
    for (int i = 0; i < gUserCount; ++i) {
        if (gActive < 0 || gUsers[i].uid != gSessions[gActive].account.uid) {
            gSelected = i;
            break;
        }
    }
}

void session_sign_out() {
    if (!gEnabled || gActive < 0) return;
#ifdef ZANDEX_HOSTED
    hosted_sign_out();
    return;
#endif
    const std::uint32_t uid = gSessions[gActive].account.uid;
    write_str("[greeter] signing out ");
    write_str(gSessions[gActive].account.name);
    write_str("\n");
    // Its windows close; its processes end.
    std::WindowInfo windows[64];
    const std::uint64_t count = fetch_windows(windows, 64);
    for (std::uint64_t i = 0; i < count; ++i) {
        if (uid_of(windows[i].ownerPID) == static_cast<long>(uid)) {
            std::compositor_control_window(windows[i].id, std::WindowControlAction::Close);
        }
    }
    if (uid != 0) {
        refresh_owners();
        for (int i = 0; i < gOwnerCount; ++i) {
            if (gOwners[i].uid == uid) zdex_process_end(static_cast<std::uint32_t>(gOwners[i].pid));
        }
    }
    for (int i = gActive; i + 1 < gSessionCount; ++i) gSessions[i] = gSessions[i + 1];
    --gSessionCount;
    gActive = -1;
    gWallpaperChanged = true;
    enter(Phase::SignIn);
    // Someone still signed in comes first (their apps wait for them).
    for (int i = 0; i < gSessionCount; ++i) {
        const int at = find_user(gSessions[i].account.uid);
        if (at >= 0) {
            gSelected = at;
            break;
        }
    }
}

const ac_account* session_account() { return gEnabled && gActive >= 0 ? &gSessions[gActive].account : nullptr; }

const char* session_user() {
    const ac_account* a = session_account();
    return a && a->uid != 0 ? a->name : "";
}

bool session_owns(const std::WindowInfo& window) {
    if (!gEnabled || gActive < 0) return true;
    const std::uint32_t uid = gSessions[gActive].account.uid;
    const long owner = uid_of(window.ownerPID);
    if (owner < 0) return true;   // a thread's window, or gone: shown
    return static_cast<std::uint32_t>(owner) == uid;
}

void user_key(char* out, std::size_t size, const char* key) {
    const char* user = session_user();
    out[0] = '\0';
    if (user[0]) {
        append(out, size, "user.");
        append(out, size, user);
        append(out, size, ".");
    }
    append(out, size, key);
}

bool spawn_in_session(const char* program, const char* const* argv) {
    const char* user = session_user();
    if (!user[0]) return std::spawn(program, argv) != fail;
    const char* wrapped[16] = { "/bin/runas", user, program };
    int n = 3;
    for (int i = 1; argv && argv[i] && n < 15; ++i) wrapped[n++] = argv[i];
    wrapped[n] = nullptr;
    return std::spawn("/bin/runas", wrapped) != fail;
}

bool greeter_key(const std::Event& event, Rect* dirty) {
    if (!gEnabled || event.type != std::EventType::Key) return false;
    const std::KeyEvent& key = event.key;
    const bool release = key.action == std::KeyEventAction::Release;
    const bool ctrl = (key.modifiers & std::KeyModifierControl) != 0;
    const bool shift = (key.modifiers & std::KeyModifierShift) != 0;
    // On the desktop: Super+L locks.
    if (gPhase == Phase::Desktop) {
        if (!release && key.keycode == std::KeyL && (key.modifiers & std::KeyModifierSuper) && gActive >= 0) {
            session_lock();
            *dirty = { 0, 0, gW, gH };
            return true;
        }
        return false;
    }
    if (release) return true;
    const bool caps = (key.modifiers & std::KeyModifierCapsLock) != 0;
    if (caps != gCaps) {
        gCaps = caps;
        changed();
    }
    *dirty = { 0, 0, gW, gH };
    changed();
    const std::uint16_t k = key.keycode;
    const bool modifierOnly = k >= std::KeyLeftControl && k <= std::KeyRightSuper;
    if (gPhase == Phase::Setup) {
        setup_key(key, ctrl, shift);
        return true;
    }
    (void)modifierOnly;
    // Lock and sign-in. The cards: arrows move, Enter picks; Escape goes
    // back to the locked account's form.
    if (gChoosing) {
        if (gUserCount > 0 && (k == std::KeyLeft || k == std::KeyUp)) {
            gSelected = (gSelected + gUserCount - 1) % gUserCount;
        } else if (gUserCount > 0 && (k == std::KeyRight || k == std::KeyDown || k == std::KeyTab)) {
            gSelected = (gSelected + 1) % gUserCount;
        } else if (k == std::KeyEnter || k == std::KeypadEnter || k == std::KeySpace) {
            choose_account(gSelected);
        } else if (k == std::KeyEscape) {
            if (gPowerOpen) {
                gPowerOpen = false;
            } else if (gPhase == Phase::Lock && gActive >= 0) {
                const int i = find_user(gSessions[gActive].account.uid);
                if (i >= 0) choose_account(i);
            }
        }
        return true;
    }
    if (k == std::KeyEscape) {
        if (gPowerOpen) gPowerOpen = false;
        else if (gNotice != Notice::None) gNotice = Notice::None;
        else if (gUserCount > 1) show_accounts();
        else clear_field(FPassword);
        return true;
    }
    if (k == std::KeyEnter || k == std::KeypadEnter) {
        try_sign_in();
        return true;
    }
    if (!form_needs_password() || waiting()) return true;
    if (k == std::KeyBackspace) {
        backspace(FPassword, ctrl);
        return true;
    }
    if (!ctrl && key.text[0]) {
        char text[sizeof(key.text) + 1] = {};
        std::memcpy(text, key.text, sizeof(key.text));
        type_into(FPassword, text);
        if (gError[0]) gError[0] = '\0';
        if (gNotice != Notice::None) gNotice = Notice::None;
    }
    return true;
}

bool greeter_pointer(const std::Event& event, std::uint16_t previousButtons, Rect* dirty) {
    if (!greeter_active() || event.type != std::EventType::Pointer) return false;
    const int x = event.pointer.x, y = event.pointer.y;
    const int hit = hit_test(x, y);
    if (hit != gHover) {
        gHover = hit;
        changed();
        *dirty = { 0, 0, gW, gH };
    }
    const std::uint16_t pressed = event.pointer.buttons & ~previousButtons;
    if ((pressed & 0x1u) == 0) return true;
    *dirty = { 0, 0, gW, gH };
    changed();
    if (gPhase == Phase::Setup) {
        if (hit >= HitPowerItem && hit < HitPowerItem + 2) {
            power_action(hit - HitPowerItem);
            return true;
        }
        if (hit == HitPower) {
            gPowerOpen = !gPowerOpen;
            return true;
        }
        gPowerOpen = false;
        if (hit >= HitSetupField && hit < HitSetupField + FCount) {
            gFocusField = hit - HitSetupField;
        } else if (hit == HitSetupCheck) {
            if (gStep == Step::Account) gAutoLogin = !gAutoLogin;
            else gSameAsAccount = !gSameAsAccount;
        } else if (hit == HitSetupBack) {
            go(gStep == Step::Root ? Step::Account : Step::Welcome);
        } else if (hit == HitSetupButton) {
            if (gStep == Step::Welcome) go(Step::Account);
            else if (gStep == Step::Account) account_next();
            else if (gStep == Step::Root) finish_onboarding();
        }
        return true;
    }
    if (hit >= HitPowerItem && hit < HitPowerItem + 2) {
        power_action(hit - HitPowerItem);
        return true;
    }
    if (hit == HitPower) {
        gPowerOpen = !gPowerOpen;
        return true;
    }
    gPowerOpen = false;
    if (hit >= HitUser && hit < HitUser + gUserCount) {
        choose_account(hit - HitUser);
    } else if (hit == HitSwitch) {
        show_accounts();
    } else if (hit == HitEye) {
        gReveal = !gReveal;
    } else if (hit == HitGo || hit == HitButton) {
        try_sign_in();
    } else if (hit == HitForgot) {
        gNotice = gNotice == Notice::Forgot ? Notice::None : Notice::Forgot;
        gError[0] = '\0';
    } else if (hit == HitRecovery) {
        gNotice = gNotice == Notice::Recovery ? Notice::None : Notice::Recovery;
        gError[0] = '\0';
    }
    // HitAccess: the accessibility options are not designed yet.
    return true;
}

void draw_greeter(ui::Canvas& canvas, const DesktopBackground* background) {
    if (!greeter_active()) return;
    load_assets();
    const ui::Theme& t = ui::theme();
    draw_background(canvas, background);
    // Over a picture of the user's own, a light veil in the wallpaper colour
    // so the dark text reads; the theme's wallpaper needs none.
    if (gPhase != Phase::Setup && background && std::strcmp(background->currentPath, kThemeWallpaper) != 0) {
        canvas.fill({ 0, 0, gW, gH }, with_alpha(t.color("wallpaper/base", t.window), 150));
    }
    switch (gPhase) {
    case Phase::Lock:
    case Phase::SignIn:
        draw_top(canvas);
        if (gChoosing) draw_choose(canvas);
        else draw_form(canvas);
        draw_status(canvas, true);
        break;
    case Phase::Setup:
        draw_setup(canvas);
        break;
    case Phase::Desktop:
        break;
    }
}
