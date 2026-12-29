// What the parts of the Windows side share (README.md). No <windows.h> here:
// layers.cpp sees the compositor's own headers, the others Windows'.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <syscall.hpp>

namespace host {

using Bytes = std::shared_ptr<const std::string>;

constexpr std::uint64_t kFailed = ~0ull;
inline std::uint64_t error(int number) { return static_cast<std::uint64_t>(-static_cast<std::int64_t>(number)); }
template <class T> T* pointer(std::uint64_t value) { return reinterpret_cast<T*>(value); }

// ---- text (text.cpp) ----
std::wstring wide(const std::string& utf8);
std::string narrow(const wchar_t* text);
inline std::string narrow(const std::wstring& text) { return narrow(text.c_str()); }
bool same_text(const std::wstring& a, const std::wstring& b);   // case aside

// ---- the program (main.cpp) ----
struct Options {
    bool snapshot = false;          // draws into a PNG and touches nothing on the screen
    std::wstring snapshotPath;
    bool keepTaskbar = false;       // Windows' own stays (tests)
};
extern Options gOptions;
const std::wstring& state_dir();    // %LOCALAPPDATA%\ZandexDesktop (ZANDEX_DESKTOP_NAME names a test's own)
const std::wstring& assets_dir();   // /System/Assets: data\Assets or System\Assets beside the program
const std::wstring& programs_dir(); // where Zandex's own apps are (files.exe, Apps\Files\...), ending in \; "" without them
const std::string& account_name();  // "maya": lower case, letters and digits
const std::string& account_display_name();
void quit();                        // gives Windows its taskbar back and ends
void restart();                     // the same, and starts again (another screen size)

// ---- the kernel's side (kernel.cpp) ----
void log(const char* format, ...) __attribute__((format(printf, 1, 2)));
void post(const std::Event& event);          // into the compositor's queue
void post_message(const std::IPCMessage& message);
void wake();                                 // an empty message: its loop goes round once
void mark_changed();                         // hosted_take_changed(), and a wake
std::int64_t unix_now_local();               // seconds, shifted to local time (kernel.cpp says why)
std::uint64_t shift_file_time(std::uint64_t fileTime);   // FILETIME -> the same clock

// ---- files (files.cpp) ----
std::uint64_t file_call(std::Syscall call, std::uint64_t a, std::uint64_t b, std::uint64_t c, bool* handled);
void watch_desktop_folder();                 // its icons are read again when a file comes or goes
bool take_desktop_folder_changed();
void put_virtual(const std::string& path, std::string bytes);
void remove_virtual_tree(const std::string& prefix);
// The Windows path behind one of the compositor's, "" when there is none.
std::wstring real_path(const std::string& path);
bool is_trash_path(const std::string& path);
std::string home_path();                     // "/Users/maya"
std::string path_for(const std::wstring& real);   // "/XTDrives/D/..."

// ---- services (services.cpp) ----
void settings_start();
bool setting_get(const std::string& key, std::string* value);
void setting_set(const std::string& key, const std::string& value);
std::uint64_t settings_page();               // the shared page's address
void settings_request(const void* request, void* reply);
void audio_request(const void* request, void* reply);
std::uint64_t audio_call(std::uint64_t command, std::uint64_t a, std::uint64_t b);
std::uint64_t net_config(std::NetConfig* out, std::uint64_t lastGeneration);
std::uint64_t accounts_call(std::uint64_t op, std::uint64_t a, std::uint64_t b);
std::uint64_t clipboard_call(std::uint64_t op, std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d);
void follow_windows_theme();                 // light or dark as Windows has it, now and later

// ---- windows and programs (windows.cpp, apps.cpp) ----
struct Pixels {
    int width = 0;
    int height = 0;
    std::vector<std::uint32_t> data;         // BGRA, not premultiplied
};
void windows_start();
std::uint64_t window_list(std::WindowInfo* out, std::uint64_t capacity);
void window_focus(std::uint64_t id);
void window_control(std::uint64_t id, std::WindowControlAction action);
bool window_icon(std::uint64_t id, Pixels* out);
void* previous_foreground();                 // the HWND that had the keys before our menus took them

// The number of a window (an HWND) in the list, 0 when it is not there.
std::uint64_t window_number(std::uint64_t window);

// ---- title bars on the programs' windows (frames.cpp) ----
constexpr int kFrameHeight = 40, kFrameSlot = 48;   // kTitleBarHeight, kControlWidth
enum FrameControl { kFrameNone = -1, kFrameClose = 0, kFrameMaximize = 1, kFrameMinimize = 2 };   // as WindowControl
struct FrameLook {
    std::uint64_t id = 0;           // the window (its HWND)
    int width = 0, height = 0;
    bool focused = false, maximized = false;
    bool canMaximize = false, canMinimize = false, canResize = false;
    int hover = kFrameNone, pressed = kFrameNone;
    std::string title;
    bool operator==(const FrameLook&) const = default;

    // The left edge of a control's slot, -1 when the window has none.
    int slot(int control) const {
        if ((control == kFrameMaximize && !canMaximize) || (control == kFrameMinimize && !canMinimize)) return -1;
        return width - kFrameSlot * (1 + (control != kFrameClose && canMaximize) + (control == kFrameMinimize));
    }
    int control_at(int x, int y) const {
        for (int control = kFrameClose; control <= kFrameMinimize && y >= 0 && y < height; ++control) {
            const int left = slot(control);
            if (left >= 0 && x >= left && x < left + kFrameSlot) return control;
        }
        return kFrameNone;
    }
};
void frames_start();
std::vector<FrameLook> frame_looks();
void frame_drawn(const FrameLook& look, std::vector<std::uint32_t> pixels);   // premultiplied
void frames_into(Pixels& picture);           // the snapshot's
inline std::uint32_t blend_over(std::uint32_t under, std::uint32_t over) {    // `over` premultiplied
    const auto part = [&](int shift) {
        const std::uint32_t value = ((over >> shift) & 0xff) + (((under >> shift) & 0xff) * (255 - (over >> 24)) + 127) / 255;
        return (value > 255 ? 255 : value) << shift;
    };
    return 0xff000000u | part(16) | part(8) | part(0);
}

void apps_start();
bool own_app(const std::string& bundle);     // Zandex's own is there: "Files"
std::wstring browser_program();              // the default browser's executable
const std::string& browser_name();
void run_program(const std::vector<std::string>& arguments);
bool file_icon(const std::string& path, int size, Pixels* out);
void allow_foreground();                     // our process may hand the foreground on
bool shell_image(const std::wstring& shellPath, int size, Pixels* out);   // the icon Explorer shows
bool icon_pixels(void* icon, int size, Pixels* out);                       // an HICON
std::string encode_png(const Pixels& pixels);

// ---- on the screen (overlay.cpp) ----
struct Size { int width, height; };
struct Area { int left, top, right, bottom; bool empty() const { return right <= left || bottom <= top; } };
Size screen_size();
bool overlay_start(int width, int height);
std::uint32_t* desktop_pixels();             // the layer under the windows (XRGB)
std::uint32_t* overlay_pixels();             // the one over them (premultiplied ARGB)
void lock_pixels();
void unlock_pixels();
// `changed` of both layers is new; `shown` is where the overlay has any pixel.
void show_layers(const Area& changed, const Area& shown, bool popupsOpen);
void grab_keyboard(bool on);
void* overlay_window();
bool is_our_window(void* window);
void press(int x, int y, bool right);        // as if pressed there, and let go
void type_text(const std::string& text);
void shell_take_over();                      // hides Windows' taskbar, keeps ours clear of windows
void shell_give_back();
bool shell_restore_when(unsigned long pid);  // the watchdog: after that process, if it left the taskbar hidden

}  // namespace host
