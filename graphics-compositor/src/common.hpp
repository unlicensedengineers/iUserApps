#pragma once

#include <cstdint.hpp>
#include <cstring.hpp>
#include <cmath.hpp>
#include <anti_aliasing.hpp>
#include <resizer.hpp>
#include <emmintrin.h>
#include <fcntl.h>
#include <instantos/paths.h>
#include <instantos/settings.h>
#include <instantos/accounts.h>
#include <math.h>
#include <new.hpp>
#include <service_protocol.hpp>
#include <syscall.hpp>
#include <time.hpp>
#include <ui/graphics.hpp>
#include <ui/theme.hpp>

#ifdef NULL
#undef NULL
#endif
#define NULL 0

constexpr std::uint64_t fail = static_cast<std::uint64_t>(-1);
constexpr std::uint32_t kFrameIntervalMs = 16;
constexpr std::uint32_t kCompositorBufferCount = 3;
constexpr std::uint32_t kBackground = 0x00101820;
constexpr std::uint32_t kBackgroundBottom = 0x001d2b3a;
constexpr std::uint32_t kTitleText = 0x00f2f5f7;
// Window frames (Zandex, Figma "Screens · Shell"): one rounded surface with a
// hairline border, a 40 px title bar in the chrome colour holding the app's
// icon (in its app colour) and name, the 40x32 controls 8 apart at the
// right, and a soft shadow in the theme's shadow colour reaching
// kShadowMargin past it.
constexpr int kBorder = 1;
constexpr int kTitleBarHeight = 40;
constexpr int kWindowCornerRadius = 12;
constexpr int kControlWidth = 48;         // a control's slot: the 40 px button and the gap
constexpr int kControlButtonWidth = 40;
constexpr int kControlButtonHeight = 32;
constexpr int kControlButtonRadius = 6;
constexpr int kControlGlyphSize = 12;
constexpr int kAppMarkSize = 16;
constexpr int kAppMarkX = 14;
constexpr int kAppMarkRadius = 0;
constexpr int kTitleIconSize = 16;
constexpr int kTitleTextX = 38;
constexpr int kShadowBlur = 40;
constexpr int kShadowOffsetY = 16;
constexpr int kShadowAlphaFocused = 40;     // of 255, at the frame's edge
constexpr int kShadowAlphaUnfocused = 20;
constexpr int kShadowMargin = kShadowBlur + kShadowOffsetY;
constexpr int kTitleIconCount = 17;   // terminal, folder, image, cube, globe, notepad, activity, settings, download (the installer), store, music, calendar, calculator, clock, mail, weather, app

// The taskbar: one bar along the bottom edge, in the chrome colour with a
// hairline on top. The launcher button and a search field on the left, app
// tiles centred (the pinned apps, then a tile per window of any other app),
// the tray and clock on the right. Windows stay kWorkAreaGap above it.
constexpr int kTaskbarHeight = 48;
constexpr int kTaskbarMargin = 0;
constexpr int kTaskbarRadius = 0;
constexpr int kWorkAreaGap = 12;
constexpr int kStartSize = 36;          // the launcher button's height
constexpr int kStartWidth = 40;
constexpr int kStartRadius = 8;
constexpr int kSearchWidth = 220;       // the search field beside it (opens the launcher)
constexpr int kSearchHeight = 32;
constexpr int kTileSize = 40;           // an app tile's width
constexpr int kTileHeight = 36;
constexpr int kTileGap = 4;
constexpr int kTileRadius = 8;
constexpr int kTileIconSize = 20;
constexpr int kTrayIconSize = 16;
constexpr int kTrayButtonSize = 32;
constexpr int kClockWidth = 80;
constexpr int kStartMarkSize = 20;
constexpr int kTooltipHeight = 26;
// The taskbar's pinned apps, in the design's order (Figma 02 Desktop):
// Files, Terminal, Browser, Store, Music, Settings. A slot whose app is not
// installed is left out.
enum PinnedSlotId { SlotFiles, SlotTerminal, SlotBrowser, SlotStore, SlotMusic, SlotSettings };
constexpr int kPinnedCount = 6;
// Quick settings' tiles, in the design's order.
enum QuickTile { TileNetwork, TileBluetooth, TileDnd, TileNightLight, TileAirplane, TileBatterySaver, kQuickTiles };
constexpr int kMaxTiles = 16;
constexpr int kBarBlurRadius = 10;
constexpr char kNotchBoldFontPath[] = INSTANTOS_FONTS_DIR "StackSansNotch-Bold.ttf";
constexpr int kResizeGripSize = 14;
constexpr std::uint64_t kMaxWindows = 64;
constexpr std::uint64_t kMaxSurfaceCache = 64;
constexpr char kBackgroundDirectory[] = INSTANTOS_BACKGROUNDS_DIR;
constexpr char kDefaultBackground[] = INSTANTOS_BACKGROUNDS_DIR "/zandex-orbit-light.png";
constexpr char kDefaultCursorPath[] = INSTANTOS_CURSORS_DIR "default.png";
constexpr char kIconDirectory[] = INSTANTOS_ICONS_DIR;
constexpr int kMaxCursorSize = 24;
// Settings › Accessibility › Pointer size (pointer.size: 0 small, 1 medium,
// 2 large) as pixels; the compositor loads the pointer again when it changes.
extern int gPointerPixels;
// Accessibility › Flash the screen for alerts: until when (ms) the flash shows.
extern std::uint64_t gFlashUntil;

struct CursorState {
    int x;
    int y;
};

using ui::Rect;

// Where the taskbar's parts are. Tiles 0..kPinnedCount-1 are the pinned
// apps; the rest stand for one window each, oldest first.
struct TaskbarTile {
    Rect rect;
    int slot;                  // the pinned app, or -1
    std::uint64_t windowId;    // the window an unpinned tile stands for
};

struct TaskbarLayout {
    Rect bar;
    Rect start;
    Rect search;  // the search field: opens the launcher, as the start button does
    Rect network; // the tray's status button (network, volume, battery); it
    Rect sound;   // opens the tray popup (both name the one button)
    Rect clock;   // the time over the date
    Rect bell;    // notifications
    int tileCount;
    TaskbarTile tiles[kMaxTiles];
};

enum class TaskbarHitKind { None, Bar, Start, Tile, Sound, Clock, Bell };

struct TaskbarHit {
    TaskbarHitKind kind;
    int tile;
};

// Where pointer input goes: a press inside a window's content holds the
// pointer for that window until every button is up.
struct PointerRoute {
    std::uint64_t grabWindowId;   // 0: none
};

struct DragState {
    std::uint64_t windowId;
    bool moving;
    bool resizing;
    int grabOffsetX;
    int grabOffsetY;
    int anchorX;
    int anchorY;
    int startWidth;
    int startHeight;
};

struct FramebufferView {
    std::uint32_t* pixels;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t pitch;
};

// The pointer image, scaled down to kMaxCursorSize by area averaging.
struct CursorImage {
    ui::Image image;
    int hotspotX = 0;
    int hotspotY = 0;

    bool loadFromFile(const char* path, int maxSize = kMaxCursorSize);
    bool ready() const { return image.valid(); }
};

// Window controls: 0 close, 1 maximize, 2 minimize (and 3, the restore
// glyph a maximized window shows instead of maximize).
enum WindowControl { kControlClose = 0, kControlMaximize = 1, kControlMinimize = 2, kControlRestore = 3 };

struct WindowControlAssets {
    // glyphs[control][0 resting, 1 pointed at, 2 on the red close].
    ui::Image glyphs[4][3];
    // The app icon a title bar's mark shows, picked by title: [icon][0 focused, 1 unfocused].
    ui::Image apps[kTitleIconCount][2];

    bool load();
};

// Two tints of one icon: [0] the text colour, [1] the accent (focused,
// open, chosen).
struct IconPair {
    ui::Image normal;
    ui::Image accent;
    const ui::Image& pick(bool accented) const { return accented ? accent : normal; }
    bool load(const char* name, int size);
};

// An app icon's colour (the theme's app/* tokens), by title_icon_index().
ui::Color app_icon_color(int icon);
// JetBrains Mono at 11 px em: the taskbar date and other small figures.
const ui::Font& mono_small();
// JetBrains Mono Medium at 13 px em: the taskbar clock.
const ui::Font& mono_medium();
// JetBrains Mono at 12 px em: figures in lists (Recent's times, sizes).
const ui::Font& mono12();
// Inter SemiBold at 13 px em: names in lists and footers.
const ui::Font& semi13_font();
// A Figma drop shadow (blur, y offset, alpha of colour) around `rect`.
void draw_drop_shadow(ui::Canvas& canvas, const Rect& rect, int radius, int blur, int dy, ui::Color color, float alpha);
// An account's initials ("Maya Chen": MC), for its avatar.
void account_initials(const struct ac_account* account, char* out);

struct TaskbarAssets {
    // The app icons at tile size, picked by title, and the pinned apps' own
    // (their bundles'; apps[slot] stands in when one has none).
    IconPair apps[kTitleIconCount];
    IconPair pinned[kPinnedCount];
    bool pinnedValid[kPinnedCount];
    ui::Image startMark;          // the Zandex mark on the start button
    ui::Image startMarkOpen;      // ... while the launcher is open
    ui::Image search;             // the search field's magnifier
    // The tray's buttons.
    IconPair network;
    IconPair networkOff;
    IconPair volumeOff;
    IconPair volumeLow;
    IconPair volumeHigh;
    IconPair battery;
    ui::Image bell;               // notifications, 16 px
    ui::Image bellOn;             // the bell while the centre is open
    // Quick settings: the tiles' 18 px icons on (on the accent) and off, the
    // split tiles' chevron, the sliders' and footer's 16 px icons.
    ui::Image qsOn[kQuickTiles];
    ui::Image qsOff[kQuickTiles];
    ui::Image qsChevronOn, qsChevron, qsSun, qsVolume[3], qsBattery, qsEdit, qsSettings, qsPower;
    // The tray popup at 16 px: the mute button [0 muted, 1 low, 2 high],
    // the outputs' kinds, the picker's and rows' chevrons, the chosen
    // output's check, the network row's icon.
    ui::Image soundButton[3];
    IconPair speaker;
    IconPair headphones;
    IconPair headset;
    IconPair plug;
    ui::Image chevronDown;
    ui::Image chevronUp;
    ui::Image chevronRight;
    ui::Image check;
    ui::Image networkRow;

    bool load();
};

// The taskbar tile under the pointer (-1: none); it shows a tooltip.
extern int gTaskbarHover;
// The tray button under the pointer (it fills while hovered).
enum class TrayHover { None, Status, Clock, Bell };
extern TrayHover gTrayHover;
// Whether the computer has a battery (the tray and the sign-in pill show
// it then). There is no battery driver yet: false.
bool battery_present();

// The window control under the pointer (drawn highlighted).
struct WindowHover {
    std::uint64_t windowId;   // 0: none
    int control;
};
extern WindowHover gWindowHover;


// The scene is drawn into one of these in turn, then presented.
struct TripleBufferState {
    std::uint32_t* pixels[kCompositorBufferCount];
    ui::Canvas buffers[kCompositorBufferCount];
    std::uint32_t nextIndex;

    TripleBufferState();
    TripleBufferState(const TripleBufferState&) = delete;
    TripleBufferState& operator=(const TripleBufferState&) = delete;
    ~TripleBufferState();

    bool initialize(std::uint32_t width, std::uint32_t height);
    ui::Canvas& acquire();
    void reset();
};

struct SurfaceCacheEntry {
    bool valid;
    std::uint64_t id;
    std::SurfaceInfo info;
    bool dirty;
    std::uint32_t dirtyX;
    std::uint32_t dirtyY;
    std::uint32_t dirtyWidth;
    std::uint32_t dirtyHeight;
    std::uint64_t generation;   // commits seen since the surface appeared
    std::uint32_t unshownLists; // window lists in a row that did not show it
};

// Window lists a surface may go unshown (and uncommitted) before its entry
// is dropped (forget_unshown_surfaces).
constexpr std::uint32_t kSurfaceForgetLists = 8;

struct DesktopBackground {
    std::uint32_t* pixels;
    std::uint32_t width;
    std::uint32_t height;
    bool ready;
    char currentPath[192];
    // The wallpaper under the taskbar, blurred (taskbar_bar_rect's size).
    std::uint32_t* barBlur;
    Rect barBlurRect;
};

struct CompositorTimingCounters {
    std::uint64_t backgroundMs;
    std::uint64_t windowFrameMs;
    std::uint64_t surfaceBlitMs;
    std::uint64_t sceneRedrawMs;
    std::uint64_t presentMs;
    std::uint64_t frames;
    std::uint64_t flipWaitMs;   // flip backend: waiting for the back buffer to leave the screen
    std::uint64_t flips;
};

extern std::WindowInfo gWindowsScratch[kMaxWindows];
extern SurfaceCacheEntry gSurfaceCache[kMaxSurfaceCache];
extern CompositorTimingCounters gTiming;

void write_str(const char* s);
void write_u64(std::uint64_t value);
void add_elapsed(std::uint64_t startMs, std::uint64_t* counter);
void report_timing_if_needed();
bool launch_file_browser();
bool launch_cube();
bool launch_background_switcher();
bool launch_terminal();
bool launch_browser();
// The taskbar's centre slots, left to right: the pinned apps, each the
// first of its choices with a bundle in /Apps or ~/Apps (platform.cpp), their
// names, the title of the windows each one's app opens (to mark the ones
// running) and its icon file.
const char* taskbar_slot_label(int slot);
const char* taskbar_slot_window_title(int slot);
const char* taskbar_slot_icon(int slot);
// The slot's icon in the title-bar set (terminal, folder, ...; kTitleIconCount).
int taskbar_slot_icon_index(int slot);
// Whether the slot's app is installed (else its tile is left out).
bool taskbar_slot_present(int slot);
// Starts an app by its bundle's name (Wallpapers, Cube ...).
bool launch_app_bundle(const char* name);
// The same with up to two arguments (a file to open ...).
bool launch_app_bundle_with(const char* name, const char* first, const char* second);
bool title_is_slot(const char* title, int slot);
// Whether the interface has an address (kept by a thread following
// NetGetConfig); the taskbar shows the "no internet" icon only when not.
// The tray popup's network row shows the rest.
extern volatile bool gNetworkOnline;
extern volatile bool gNetworkPresent;      // there is a NIC
extern volatile bool gNetworkLinkUp;       // its cable is in
extern volatile std::uint32_t gNetworkAddress;
// Opens Settings at `page` ("sound", "ethernet", ...) when it is installed.
bool launch_settings(const char* page);
// Opens the Task Manager (Ctrl+Shift+Esc) when it is installed.
bool launch_task_manager();
void start_network_watch(std::Handle wakeQueue);

// The tray's sound (sound.cpp): audio-manager's master volume and mute and
// the output's name, polled by a thread, set by the popup, the wheel over
// the icon and the volume keys.
struct SoundState {
    bool available;          // audio-manager answers and has an output
    bool muted;
    bool automatic;          // the output is auto (the device plugged in last)
    std::uint32_t volume;    // 0..100
    std::uint32_t device;    // the output's device slot
    char label[64];          // the output's name
    char driver[16];         // its driver ("hda", "usb-audio")
    std::uint32_t jacks;     // 1 headphone, 2 line-out
};
SoundState sound_state();
std::uint32_t sound_generation();   // changes whenever the state does
void start_sound_watch(std::Handle wakeQueue);
// The volume keys (Press/Repeat), and Escape while the popup is open;
// whether the event was one. *dirty grows by what to redraw.
bool sound_key(const std::Event& event, const TaskbarLayout& layout, Rect* dirty);
// The clipboard's history (Super+V; clipboard_ui.cpp): a card above the
// taskbar. While it is open it takes the keys (the keyboard is grabbed) and
// the pointer.
bool clipboard_popup_open();
// The theme was read again: its icons in the new colours.
void clipboard_theme_changed();
// Super+V opens (or closes) it; while open, every key is its. True: the key
// was its; `dirty` grows by what to repaint.
bool clipboard_key(const std::Event& event, const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH,
                   Rect* dirty);
// The pointer while it is open (true: always, then).
bool clipboard_pointer(const std::Event& event, std::uint16_t previousButtons, const TaskbarLayout& layout,
                       std::uint32_t screenW, std::uint32_t screenH, Rect* dirty);
// An entry was chosen: true once, and the focused window is to get Ctrl+V.
bool clipboard_take_paste();
// The clipboard changed while it is open (another program copied): reread.
bool clipboard_refresh(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH, Rect* dirty);
Rect clipboard_popup_rect(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH);
void draw_clipboard_popup(ui::Canvas& canvas, const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH);
// Changes whenever what the card shows does (the GL backend's texture key).
std::uint64_t clipboard_popup_generation();

// The start menu (start.cpp; plans/start-menu.md): the start button, a tap
// of Super or Ctrl+Esc opens it. While it is open it has the keyboard
// (grabbed) and the pointer over it; a press elsewhere closes it.
bool start_menu_open();
void start_menu_toggle();
void start_menu_close();
// Super's tap, Ctrl+Esc, and every key while it is open. True: the key was
// its; `dirty` grows by what to repaint.
bool start_key(const std::Event& event, const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH,
               Rect* dirty);
// The pointer while it is open. True: taken (false: the press was on the
// taskbar's tiles or tray, which act on it as usual; the menu closed).
bool start_pointer(const std::Event& event, std::uint16_t previousButtons, const TaskbarLayout& layout,
                   std::uint32_t screenW, std::uint32_t screenH, Rect* dirty);
Rect start_menu_rect(const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH);
void draw_start_menu(ui::Canvas& canvas, const TaskbarLayout& layout, std::uint32_t screenW, std::uint32_t screenH);
// Changes whenever what the menu shows does (the GL texture key).
std::uint64_t start_menu_generation();
// The theme was read again: the menu's icons are made again when next drawn.
void start_menu_theme_changed();

// The sign-in, lock and first-start screens and the sessions (greeter.cpp).
// `enabled`: login started the compositor with --greeter.
// recovered: login started us again after a crash; who was signed in stays so.
void greeter_start(bool enabled, bool recovered, std::uint32_t width, std::uint32_t height);
void start_greeter_ticker(std::Handle wakeQueue);
// The signed-in account's wallpaper (or the theme's).
void load_session_background(DesktopBackground* background, std::uint32_t width, std::uint32_t height);
bool greeter_enabled();
// A screen covers the desktop: it takes every key and the pointer.
bool greeter_active();
bool greeter_key(const std::Event& event, Rect* dirty);
bool greeter_pointer(const std::Event& event, std::uint16_t previousButtons, Rect* dirty);
void draw_greeter(ui::Canvas& canvas, const DesktopBackground* background);
std::uint64_t greeter_generation();
// Once a pass: the lock screen's clock, the wait after wrong passwords.
void greeter_tick();
// Someone signed in or out: the wallpaper is theirs (true once).
bool greeter_take_wallpaper();
void session_lock();
void session_switch_user();
void session_sign_out();
// The signed-in account (null without the greeter or before anyone signs in).
const struct ac_account* session_account();
// Its home folder, whose .config/theme.json the desktop follows (null: $HOME).
const char* session_home();
// The theme was read again: the screens' icons in the new colours.
void greeter_theme_changed();
// Sends an empty message to the queue whenever a setting changes.
void start_settings_watch(std::Handle wakeQueue);
// Its name, "" for root or none: apps start as it, its settings are its own.
const char* session_user();
// The window belongs to whoever is on screen (always, without the greeter).
bool session_owns(const std::WindowInfo& window);
// A setting's key for the signed-in account ("user.NAME.KEY"; KEY for root).
void user_key(char* out, std::size_t size, const char* key);
// Starts a program as the signed-in account (argv[0] is the program).
bool spawn_in_session(const char* program, const char* const* argv);

// Whether Quick settings (the tray's status button's panel) is open.
extern bool gSoundPopup;
// Quick settings (Figma "05 Quick settings"): six tiles in two columns,
// the brightness and volume sliders, the media card while something plays,
// the footer.
struct SoundPopupLayout {
    Rect card;
    Rect tiles[kQuickTiles];
    Rect tileMore[kQuickTiles];   // the split tiles' chevron strip (empty for the others)
    Rect brightButton, brightTrack, brightSlider, brightValue;
    Rect muteButton, track, slider, percent, volumeMore;
    Rect media;                   // empty while nothing plays
    Rect footer, edit, settings, power;
};
// Night light and brightness (Quick settings), applied to the scene as it is
// drawn (apply_display_filter).
extern bool gNightLight;
extern int gBrightness;           // percent, 30..100
void apply_display_filter(ui::Canvas& canvas);
void load_display_settings();
// The power dialog (Figma "10 Power dialog"): lock, sign out, sleep,
// restart, shut down over the dimmed desktop.
void power_dialog_open();
// An update is downloaded and waits for the restart (update-manager's
// update.state "ready"): Restart and Shut down become "Update and ...".
bool update_ready();
// Restart or shut down; with an update ready, update-manager puts its boot
// files in place and restarts (or turns off) itself, so the next start
// installs it. Falls back to restarting directly if it does not answer.
void system_power(bool restart);
// Virtual desktops (desktops.cpp): Super+Left/Right, the switcher's tabs.
int desktop_count();
int desktop_current();
int desktop_of(std::uint64_t windowId);
void desktops_track(const std::WindowInfo* windows, std::uint64_t count);
void desktop_switch(int target);
void desktop_add();
bool desktops_key(const std::Event& event);
// Tells the launcher Super was used in a shortcut (no tap opens it).
void start_super_used();
bool switcher_pointer(const std::Event& event, std::uint16_t previousButtons, int screenW, int screenH);
// Snap layouts (snap.cpp; Figma 08): the card under a maximize button.
bool snap_open();
void snap_hover(const std::WindowInfo* windows, std::uint64_t count, int x, int y, int hoverWindowControl,
                std::uint64_t hoverWindow, Rect* dirty);
bool snap_press(const std::WindowInfo* windows, std::uint64_t count, int x, int y, int screenW, int barY, Rect* dirty);
void draw_snap(ui::Canvas& canvas);
// The window switcher (switcher.cpp; Figma 07): Alt+Tab.
bool switcher_open();
bool switcher_key(const std::Event& event, const std::WindowInfo* windows, std::uint64_t count);
void draw_switcher(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t count, struct SurfaceCacheEntry* cache,
                   const struct TaskbarAssets* assets);
// The notification centre and calendar (notify.cpp; Figma 06): the clock or
// the bell opens it.
bool notify_center_open();
long notify_unread();   // the bell's badge
Rect notify_center_rect(const TaskbarLayout& layout);
bool notify_key(const std::Event& event, Rect* dirty, const TaskbarLayout& layout);
bool notify_pointer(const std::Event& event, const TaskbarLayout& layout, std::uint16_t previousButtons, Rect* dirty);
void draw_notify_center(ui::Canvas& canvas, const TaskbarLayout& layout);
bool power_dialog_active();
bool power_dialog_key(const std::Event& event);
bool power_dialog_pointer(const std::Event& event, std::uint16_t previousButtons);
Rect power_dialog_rect(std::uint32_t width, std::uint32_t height);
void draw_power_dialog(ui::Canvas& canvas, std::uint32_t width, std::uint32_t height);
// Inter SemiBold at 18 px em: dialog titles.
const ui::Font& semi18_font();
// A line icon of /System/Assets/icons, `size` px, tinted.
bool load_line_icon(ui::Image* image, const char* name, int size, ui::Color color);
// The same, loaded once (a small cache by name, size and colour).
const ui::Image& named_line_icon(const char* name, int size, ui::Color color);
// Overlays (overlay.cpp; Figma 11): the volume pill, notification banners.
void volume_overlay_show();
bool overlays_ticking();
void overlays_update(bool* dirty);
bool overlays_press(int x, int y, int screenW);
void draw_overlays(ui::Canvas& canvas, int barY);
// The desktop's icons and context menus (desktop.cpp; Figma 09).
bool desktop_menu_open();
void desktop_icons_changed();
bool desktop_key(const std::Event& event);
bool desktop_pointer(const std::Event& event, std::uint16_t previousButtons, bool onDesktop, int screenW, int barY,
                     Rect* dirty);
void draw_desktop_icons(ui::Canvas& canvas, int barY);
void draw_desktop_menus(ui::Canvas& canvas);
SoundPopupLayout sound_popup_layout(const TaskbarLayout& layout);
// The popup's part of a pointer event: the icon (opens/closes it), the
// wheel over the icon or popup, presses and drags in it, a press outside
// (closes it). True when it took the event; *dirty grows by what to redraw.
bool sound_pointer(const std::Event& event, const TaskbarLayout& layout, std::uint16_t previousButtons, Rect* dirty);
// Whether (x, y) is on the open popup (its input is not the windows').
bool sound_popup_contains(const TaskbarLayout& layout, int x, int y);
void draw_sound_popup(ui::Canvas& canvas, const TaskbarLayout& layout, const TaskbarAssets* assets);
// The tray icon for the state.
const IconPair* sound_tray_icon(const TaskbarAssets* assets, const SoundState& state);
// Screenshots (screenshot.cpp): PrintScreen saves the screen, Shift+PrintScreen
// freezes it and saves the area dragged, as ~/Pictures/screenshot_DATE[_N].png.
// A capture fills `out` (width x height, BGRA, no pointer); false if it cannot.
using ScreenCapture = bool (*)(std::uint32_t* out, void* context);
void screenshot_init(std::uint32_t width, std::uint32_t height);
// Keys: PrintScreen, and every key while selecting. True when it took the event.
bool screenshot_key(const std::Event& event, ScreenCapture capture, void* context, bool* fullRedraw);
// The pointer while selecting (all of it); *dirty grows by what to redraw.
bool screenshot_pointer(const std::Event& event, std::uint16_t previousButtons, Rect* dirty, bool* fullRedraw);
bool screenshot_selecting();
const std::uint32_t* screenshot_frozen();          // the screen the selection is over
std::uint32_t screenshot_frozen_generation();      // changes with each new frozen screen
Rect screenshot_selection();                       // empty until a drag starts
Rect screenshot_hint_rect();
void draw_screenshot_hint(ui::Canvas& canvas);
// The CPU path: the frozen screen, dimmed but for the selection, over `area`.
void draw_screenshot_overlay(ui::Canvas& canvas, const Rect& area);
bool decode_event_message(const std::IPCMessage& message, std::Event* event);
bool has_png_suffix(const char* name);
void append_text(char* buffer, std::size_t capacity, const char* text);

void present_texel_row_to_framebuffer(const std::uint32_t* srcWords, std::uint32_t* dst, std::uint32_t count);

// `path` is a PNG/JPEG, or kThemeWallpaper: the theme's own, drawn from its
// wallpaper tokens at the screen's size (the default).
constexpr char kThemeWallpaper[] = "theme:";
bool load_background(DesktopBackground* background, std::uint32_t width, std::uint32_t height, const char* path);
bool load_first_available_background(DesktopBackground* background, std::uint32_t width, std::uint32_t height);
void draw_background(ui::Canvas& canvas, const DesktopBackground* background);

Rect cursor_rect(const CursorState& cursor, const CursorImage& cursorImage);
Rect clamp_rect(const Rect& rect, std::uint32_t width, std::uint32_t height);
void present_rect_to_framebuffer(const ui::Canvas& source, const FramebufferView& target, const Rect& rect);
void present_cursor_move(const ui::Canvas& scene, const FramebufferView& fb, const CursorState& oldCursor, const CursorState& newCursor, const CursorImage& cursorImage);
void move_cursor(const FramebufferView& fb, CursorState* cursor, int x, int y);
void present_to_framebuffer(const ui::Canvas& source, const FramebufferView& target);

bool build_hello_reply(const std::IPCMessage& message, std::services::graphics_compositor::HelloReply* reply);
bool build_background_reply(const std::IPCMessage& message, std::services::graphics_compositor::SetBackgroundReply* reply, DesktopBackground* background, std::uint32_t width, std::uint32_t height, bool* sceneDirty);

int frame_width(const std::WindowInfo& window);
int frame_height(const std::WindowInfo& window);
bool is_window_visible(const std::WindowInfo& window);
SurfaceCacheEntry* find_surface_cache(SurfaceCacheEntry* cache, std::uint64_t surfaceId);
void remember_surface(SurfaceCacheEntry* cache, const std::SurfaceInfo& info);
void forget_unshown_surfaces(SurfaceCacheEntry* cache, const std::WindowInfo* windows, std::uint64_t windowCount);
bool pump_surface_updates(SurfaceCacheEntry* cache);
std::uint64_t fetch_windows(std::WindowInfo* windows, std::uint64_t capacity);
Rect consume_surface_dirty_rect(const std::WindowInfo* windows, std::uint64_t windowCount, SurfaceCacheEntry* cache, std::uint32_t width, std::uint32_t height);
void clear_surface_dirty_flags(SurfaceCacheEntry* cache);

int window_control_slot_from_left(int control);
Rect window_control_rect(const std::WindowInfo& window, int control);
int title_icon_index(const char* title);
void draw_window_frame(ui::Canvas& canvas, const std::WindowInfo& window, const WindowControlAssets* controls);
void draw_window_title(ui::Canvas& canvas, const std::WindowInfo& window, const WindowControlAssets* controls);
void blit_window_surface(ui::Canvas& canvas, const std::WindowInfo& window, const SurfaceCacheEntry* surfaceEntry);

Rect taskbar_bar_rect(std::uint32_t screenWidth, std::uint32_t screenHeight);
// The lowest a window's frame may reach.
int work_area_bottom(std::uint32_t screenHeight);
// Maximizes window `id` into the work area: its frame 8 px in from the
// screen's edges and kWorkAreaGap above the taskbar.
std::uint64_t maximize_window(std::uint64_t id, std::uint32_t screenWidth, std::uint32_t screenHeight);
TaskbarLayout taskbar_layout(std::uint32_t screenWidth, std::uint32_t screenHeight, const std::WindowInfo* windows, std::uint64_t windowCount);
TaskbarHit taskbar_hit(const TaskbarLayout& layout, int x, int y);
// A tile's tooltip, above it (empty for -1).
Rect taskbar_tooltip_rect(const TaskbarLayout& layout, int tile, const std::WindowInfo* windows, std::uint64_t windowCount);
// A click on a tile: focus or minimize its app's window, or start the app.
// True when windows changed.
bool taskbar_click(const TaskbarLayout& layout, int tile, const std::WindowInfo* windows, std::uint64_t windowCount);
bool launch_taskbar_slot(int slot);
void draw_taskbar(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount, const TaskbarAssets* assets, const DesktopBackground* background);
void redraw_scene(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount, SurfaceCacheEntry* cache, const DesktopBackground* background, const TaskbarAssets* taskbar, const WindowControlAssets* controls);
void redraw_scene_rect(ui::Canvas& canvas, const std::WindowInfo* windows, std::uint64_t windowCount, SurfaceCacheEntry* cache, const DesktopBackground* background, const Rect& dirty, const TaskbarAssets* taskbar, const WindowControlAssets* controls);

const std::WindowInfo* top_window_at(const std::WindowInfo* windows, std::uint64_t count, int x, int y);
void route_pointer_to_window(const std::Event& event, const std::WindowInfo* windows, std::uint64_t count,
                             std::uint32_t screenWidth, std::uint32_t screenHeight,
                             const DragState& drag, PointerRoute* route);
const std::WindowInfo* window_by_id(const std::WindowInfo* windows, std::uint64_t count, std::uint64_t id);
// A window the compositor put over the whole screen (WindowStateFullscreen):
// its content at the screen's origin, no frame, shadow or title bar.
// Drawn without a frame: fullscreen, or a popup.
bool is_fullscreen(const std::WindowInfo& window);
// A popup (WindowFlagPopup): a program's menu, drop-down or tooltip. No frame,
// no tile, never focused, over every ordinary window; fetch_windows lists them
// last, at their content's position.
bool is_popup(const std::WindowInfo& window);
// The topmost visible window is fullscreen: the taskbar hides.
bool fullscreen_on_top(const std::WindowInfo* windows, std::uint64_t count);
Rect window_frame_rect(const std::WindowInfo& window);
// The frame and its shadow: what must be repainted when the window moves.
Rect window_damage_rect(const std::WindowInfo& window);
// The control (WindowControl) at a point of the window, or -1.
int window_control_at(const std::WindowInfo& window, int x, int y);
bool pointer_on_close(const std::WindowInfo& window, int x, int y);
bool pointer_on_maximize(const std::WindowInfo& window, int x, int y);
bool pointer_on_minimize(const std::WindowInfo& window, int x, int y);
bool pointer_on_resize_grip(const std::WindowInfo& window, int x, int y);
bool pointer_on_titlebar(const std::WindowInfo& window, int x, int y);
void begin_move(DragState* drag, const std::WindowInfo& window, int pointerX, int pointerY);
void begin_resize(DragState* drag, const std::WindowInfo& window, int pointerX, int pointerY);
void clear_drag(DragState* drag);
bool handle_pointer_event(const std::Event& event, const std::WindowInfo* windows, std::uint64_t windowCount, std::uint32_t screenWidth, std::uint32_t screenHeight, DragState* drag, std::uint16_t* buttons, Rect* windowDirty);

// ---- motion (motion.cpp) -------------------------------------------------------
// What a moving thing looks like this frame: its opacity (0..1), an offset
// and a scale about its middle (the software backends leave the scale out).
struct Motion {
    float opacity;
    float dx;
    float dy;
    float scale;
};
enum class MotionPopup : std::uint8_t { Start, Clipboard, Sound, Boot };
// Something gone that fades out: a closed window (its last WindowInfo) or a
// closed popup, with a picture of it from the last frame (software backends;
// null for the GL backend, which draws it from its textures).
struct MotionGhost {
    bool window;
    std::WindowInfo info;
    MotionPopup popup;
    Rect rect;
    int radius;
    const std::uint32_t* pixels;
    Motion motion;
};
// Copies `rect` of the last frame into `out` (rect.width x rect.height).
using MotionCapture = bool (*)(const Rect& rect, std::uint32_t* out, void* context);
void motion_set_capture(MotionCapture capture, void* context);
// A thread that wakes the event loop (an empty message) while things move.
void motion_start_ticker(std::Handle wakeQueue);
// Once a pass, before drawing: the windows as they are now (new, gone,
// minimized, restored) and each popup's state.
void motion_track_windows(const std::WindowInfo* windows, std::uint64_t count, SurfaceCacheEntry* cache);
void motion_track_popup(MotionPopup popup, bool open, const Rect& card, int radius);
// After drawing: animations that ended are logged and dropped.
void motion_end_pass();
// The boot screen (the framebuffer as the kernel left it, `pixels` copied:
// width x height) fading out over the first frames.
void motion_boot_fade(std::uint32_t* pixels, int width, int height);
bool motion_active();
// What moving things cover this frame.
Rect motion_dirty();
// A window's motion (false: drawn as it is).
bool motion_window(const std::WindowInfo& window, Motion* out);
// A minimized window still on its way out (drawn although not visible).
bool motion_draws_hidden(const std::WindowInfo& window);
// A new window still waiting for its first frame (not drawn yet).
bool motion_hides(const std::WindowInfo& window);
// An open popup's motion (false: drawn as it is).
bool motion_popup(MotionPopup popup, Motion* out);
// The fading ghosts: indices 0 .. motion_ghost_count()-1, false for unused.
int motion_ghost_count();
bool motion_ghost(int index, MotionGhost* out);
