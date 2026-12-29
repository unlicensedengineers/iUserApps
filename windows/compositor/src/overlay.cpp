// The two layers on the real screen: the desktop as the bottom-most window,
// what lies over the programs as a see-through one on top of them all; the
// pointer and the keys they get, and Windows' own taskbar put away while
// they are up.
#include "host.hpp"

#include <windows.h>
#include <windowsx.h>

#include <shellapi.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace host {

namespace {

constexpr ULONG_PTR kOurs = 0x5a4e4458;   // marks the keys we send ourselves
constexpr UINT kShow = WM_APP + 1, kPopups = WM_APP + 2, kGrab = WM_APP + 3, kAppBar = WM_APP + 4;
constexpr int kBarSpace = 48 + 12;        // kTaskbarHeight + kWorkAreaGap: windows stay above
constexpr UINT_PTR kWatchTimer = 1;

int gWidth = 0, gHeight = 0;
HWND gDesktop = nullptr, gOverlay = nullptr;
HDC gDesktopDc = nullptr, gOverlayDc = nullptr;
std::uint32_t* gDesktopBits = nullptr;
std::uint32_t* gOverlayBits = nullptr;
std::mutex gPixels;

// Between show_layers and the windows' thread.
std::mutex gShowLock;
Area gChanged = {}, gShown = {};
bool gShowPosted = false;

std::atomic<bool> gPopupsOpen { false };
std::atomic<bool> gGrabbed { false };
std::atomic<HWND> gPrevious { nullptr };
std::atomic<bool> gTaken { false };
HWND gBar = nullptr;                      // the app bar that keeps our space free
UINT gTaskbarCreated = 0;

Area unite(const Area& a, const Area& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return { a.left < b.left ? a.left : b.left, a.top < b.top ? a.top : b.top, a.right > b.right ? a.right : b.right,
             a.bottom > b.bottom ? a.bottom : b.bottom };
}

// ---- the pointer ----

void post_pointer(std::PointerEventAction action, std::uint16_t buttons, int x, int y, int wheel = 0) {
    std::Event event = {};
    event.type = std::EventType::Pointer;
    event.pointer.action = action;
    event.pointer.buttons = buttons;
    event.pointer.x = x;
    event.pointer.y = y;
    event.pointer.deltaY = wheel;
    post(event);
}

// A press somewhere else closes our menus; where is nobody's business.
void press_elsewhere() {
    post_pointer(std::PointerEventAction::Button, 1, -1, -1);
    post_pointer(std::PointerEventAction::Button, 0, -1, -1);
}

std::uint16_t buttons_of(WPARAM keys) {
    return static_cast<std::uint16_t>(((keys & MK_LBUTTON) ? 1 : 0) | ((keys & MK_RBUTTON) ? 2 : 0) | ((keys & MK_MBUTTON) ? 4 : 0));
}

bool pointer_message(HWND window, UINT message, WPARAM w, LPARAM l) {
    static int wheel = 0;
    POINT at = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
    switch (message) {
    case WM_MOUSEMOVE: {
        ClientToScreen(window, &at);
        TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, window, 0 };
        TrackMouseEvent(&track);
        post_pointer(std::PointerEventAction::Move, buttons_of(w), at.x, at.y);
        return true;
    }
    case WM_MOUSELEAVE: post_pointer(std::PointerEventAction::Move, 0, -1, -1); return true;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        SetCapture(window);
        ClientToScreen(window, &at);
        post_pointer(std::PointerEventAction::Button, buttons_of(w), at.x, at.y);
        return true;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        ClientToScreen(window, &at);
        post_pointer(std::PointerEventAction::Button, buttons_of(w), at.x, at.y);
        if (buttons_of(w) == 0) ReleaseCapture();
        return true;
    case WM_MOUSEWHEEL: {   // (already in screen coordinates)
        wheel += GET_WHEEL_DELTA_WPARAM(w);
        const int notches = wheel / WHEEL_DELTA;
        wheel -= notches * WHEEL_DELTA;
        if (notches) post_pointer(std::PointerEventAction::Scroll, buttons_of(GET_KEYSTATE_WPARAM(w)), at.x, at.y, notches);
        return true;
    }
    default: return false;
    }
}

// ---- the keyboard ----

std::uint16_t key_code(WPARAM key, LPARAM l) {
    const bool extended = (l & (1 << 24)) != 0;
    if (key >= 'A' && key <= 'Z') return static_cast<std::uint16_t>(std::KeyA + (key - 'A'));
    if (key >= '1' && key <= '9') return static_cast<std::uint16_t>(std::Key1 + (key - '1'));
    if (key >= VK_F1 && key <= VK_F12) return static_cast<std::uint16_t>(std::KeyF1 + (key - VK_F1));
    if (key >= VK_NUMPAD1 && key <= VK_NUMPAD9) return static_cast<std::uint16_t>(std::Keypad1 + (key - VK_NUMPAD1));
    switch (key) {
    case '0': return std::Key0;
    case VK_NUMPAD0: return std::Keypad0;
    case VK_RETURN: return extended ? std::KeypadEnter : std::KeyEnter;
    case VK_ESCAPE: return std::KeyEscape;
    case VK_BACK: return std::KeyBackspace;
    case VK_TAB: return std::KeyTab;
    case VK_SPACE: return std::KeySpace;
    case VK_OEM_MINUS: return std::KeyMinus;
    case VK_OEM_PLUS: return std::KeyEqual;
    case VK_OEM_4: return std::KeyLeftBracket;
    case VK_OEM_6: return std::KeyRightBracket;
    case VK_OEM_5: return std::KeyBackslash;
    case VK_OEM_1: return std::KeySemicolon;
    case VK_OEM_7: return std::KeyApostrophe;
    case VK_OEM_3: return std::KeyGrave;
    case VK_OEM_COMMA: return std::KeyComma;
    case VK_OEM_PERIOD: return std::KeyPeriod;
    case VK_OEM_2: return std::KeySlash;
    case VK_OEM_102: return std::KeyNonUsBackslash;
    case VK_CAPITAL: return std::KeyCapsLock;
    case VK_INSERT: return std::KeyInsert;
    case VK_HOME: return std::KeyHome;
    case VK_PRIOR: return std::KeyPageUp;
    case VK_DELETE: return std::KeyDelete;
    case VK_END: return std::KeyEnd;
    case VK_NEXT: return std::KeyPageDown;
    case VK_RIGHT: return std::KeyRight;
    case VK_LEFT: return std::KeyLeft;
    case VK_DOWN: return std::KeyDown;
    case VK_UP: return std::KeyUp;
    case VK_DIVIDE: return std::KeypadSlash;
    case VK_MULTIPLY: return std::KeypadAsterisk;
    case VK_SUBTRACT: return std::KeypadMinus;
    case VK_ADD: return std::KeypadPlus;
    case VK_DECIMAL: return std::KeypadPeriod;
    case VK_APPS: return std::KeyApplication;
    case VK_CONTROL: return extended ? std::KeyRightControl : std::KeyLeftControl;
    case VK_MENU: return extended ? std::KeyRightAlt : std::KeyLeftAlt;
    case VK_SHIFT: return std::KeyLeftShift;
    default: return std::KeyNone;
    }
}

std::uint16_t modifiers() {
    const auto down = [](int key) { return (GetKeyState(key) & 0x8000) != 0; };
    return static_cast<std::uint16_t>((down(VK_SHIFT) ? std::KeyModifierShift : 0) | (down(VK_CONTROL) ? std::KeyModifierControl : 0) |
                                      (down(VK_MENU) ? std::KeyModifierAlt : 0) |
                                      ((GetKeyState(VK_CAPITAL) & 1) ? std::KeyModifierCapsLock : 0) |
                                      ((GetKeyState(VK_NUMLOCK) & 1) ? std::KeyModifierNumLock : 0));
}

void post_key(std::KeyEventAction action, std::uint16_t code, std::uint16_t mods, const std::string& text = {}) {
    std::Event event = {};
    event.type = std::EventType::Key;
    event.key.action = action;
    event.key.keycode = code;
    event.key.modifiers = mods;
    text.copy(event.key.text, sizeof(event.key.text) - 1);
    post(event);
}

void key_message(HWND window, UINT message, WPARAM key, LPARAM l) {
    if (key == VK_LWIN || key == VK_RWIN) return;   // the hook's (below)
    const bool up = message == WM_KEYUP || message == WM_SYSKEYUP;
    std::wstring typed;
    MSG next;
    while (!up && PeekMessageW(&next, window, WM_CHAR, WM_CHAR, PM_REMOVE)) {
        if (next.wParam >= 32 && next.wParam != 127) typed.push_back(static_cast<wchar_t>(next.wParam));
    }
    const std::uint16_t mods = modifiers();
    std::string text = narrow(typed);
    if ((mods & std::KeyModifierControl) && text.empty() && key >= 'A' && key <= 'Z') text = std::string(1, static_cast<char>(key | 32));
    const std::uint16_t code = key_code(key, l);
    if (code == std::KeyNone && text.empty()) return;
    post_key(up ? std::KeyEventAction::Release : (l & (1 << 30)) ? std::KeyEventAction::Repeat : std::KeyEventAction::Press, code, mods,
             up ? std::string() : text);
}

// A tap of the Windows key opens our start menu, not Windows'; with another
// key it stays Windows'. Ctrl+Esc too.
bool front_is_fullscreen() {
    HWND front = GetForegroundWindow();
    RECT frame;
    if (!front || is_our_window(front) || !GetWindowRect(front, &frame)) return false;
    wchar_t name[32] = {};
    GetClassNameW(front, name, 32);
    if (!lstrcmpW(name, L"Progman") || !lstrcmpW(name, L"WorkerW")) return false;
    return frame.left <= 0 && frame.top <= 0 && frame.right >= GetSystemMetrics(SM_CXSCREEN) && frame.bottom >= GetSystemMetrics(SM_CYSCREEN);
}

LRESULT CALLBACK watch_keys(int code, WPARAM message, LPARAM l) {
    static bool down = false, alone = false, escape = false;
    const auto& key = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(l);
    if (code != HC_ACTION || key.dwExtraInfo == kOurs) return CallNextHookEx(nullptr, code, message, l);
    const bool pressed = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    if (key.vkCode == VK_LWIN || key.vkCode == VK_RWIN) {
        if (pressed) {
            if (!down) alone = true;
            down = true;
        } else {
            const bool tap = down && alone;
            down = false;
            if (tap && !front_is_fullscreen()) {
                // Windows sees another key in between, so no tap of its own.
                INPUT keys[3] = {};
                for (INPUT& input : keys) {
                    input.type = INPUT_KEYBOARD;
                    input.ki.dwExtraInfo = kOurs;
                }
                keys[0].ki.wVk = keys[1].ki.wVk = 0xE8;
                keys[1].ki.dwFlags = KEYEVENTF_KEYUP;
                keys[2].ki.wVk = static_cast<WORD>(key.vkCode);
                keys[2].ki.dwFlags = KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY;
                SendInput(3, keys, sizeof(INPUT));
                post_key(std::KeyEventAction::Press, std::KeyLeftSuper, std::KeyModifierSuper);
                post_key(std::KeyEventAction::Release, std::KeyLeftSuper, 0);
                return 1;
            }
        }
    } else if (key.vkCode == VK_ESCAPE && (escape || (pressed && (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                                                      !(GetAsyncKeyState(VK_SHIFT) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000)))) {
        if (pressed && !escape) post_key(std::KeyEventAction::Press, std::KeyEscape, std::KeyModifierControl);
        escape = pressed;
        return 1;
    } else if (pressed && key.vkCode != 0xE8) {
        alone = false;
    }
    return CallNextHookEx(nullptr, code, message, l);
}

void key_loop() {
    SetWindowsHookExW(WH_KEYBOARD_LL, watch_keys, GetModuleHandleW(nullptr), 0);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
}

// ---- Windows' taskbar ----

std::wstring state_file() { return state_dir() + L"\\taskbar.state"; }

template <class F> void each_taskbar(F&& f) {
    if (HWND bar = FindWindowW(L"Shell_TrayWnd", nullptr)) f(bar);
    HWND other = nullptr;
    while ((other = FindWindowExW(nullptr, other, L"Shell_SecondaryTrayWnd", nullptr))) f(other);
}

void hide_taskbars() {
    each_taskbar([](HWND bar) {
        if (IsWindowVisible(bar)) ShowWindow(bar, SW_HIDE);
    });
}

UINT_PTR taskbar_message(DWORD message, LPARAM value = 0) {
    APPBARDATA data = {};
    data.cbSize = sizeof(data);
    data.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    data.lParam = value;
    return SHAppBarMessage(message, &data);
}

// Puts Windows' taskbar back as the file says it was.
void restore_from_file() {
    HANDLE file = CreateFileW(state_file().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    char digit = '2';
    DWORD got = 0;
    if (!ReadFile(file, &digit, 1, &got, nullptr) || digit < '0' || digit > '3') digit = '2';
    CloseHandle(file);
    each_taskbar([](HWND bar) { ShowWindow(bar, SW_SHOWNA); });
    taskbar_message(ABM_SETSTATE, digit - '0');
    DeleteFileW(state_file().c_str());
}

void keep_space() {
    APPBARDATA data = {};
    data.cbSize = sizeof(data);
    data.hWnd = gBar;
    data.uCallbackMessage = kAppBar;
    SHAppBarMessage(ABM_NEW, &data);
    data.uEdge = ABE_BOTTOM;
    data.rc = { 0, gHeight - kBarSpace, gWidth, gHeight };
    SHAppBarMessage(ABM_QUERYPOS, &data);
    data.rc = { 0, gHeight - kBarSpace, gWidth, gHeight };
    SHAppBarMessage(ABM_SETPOS, &data);
}

// ---- the windows ----

void show() {
    Area changed, shown;
    {
        std::lock_guard<std::mutex> guard(gShowLock);
        changed = gChanged;
        shown = gShown;
        gChanged = {};
        gShowPosted = false;
    }
    if (!changed.empty()) {
        const RECT area = { changed.left, changed.top, changed.right, changed.bottom };
        InvalidateRect(gDesktop, &area, FALSE);
    }
    if (shown.empty()) {
        if (IsWindowVisible(gOverlay)) ShowWindow(gOverlay, SW_HIDE);
        return;
    }
    static Area last = {};
    POINT at = { shown.left, shown.top };
    POINT from = at;
    SIZE size = { shown.right - shown.left, shown.bottom - shown.top };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UPDATELAYEREDWINDOWINFO info = {};
    info.cbSize = sizeof(info);
    info.pptDst = &at;
    info.psize = &size;
    info.hdcSrc = gOverlayDc;
    info.pptSrc = &from;
    info.pblend = &blend;
    info.dwFlags = ULW_ALPHA;
    RECT dirty = { changed.left - shown.left, changed.top - shown.top, changed.right - shown.left, changed.bottom - shown.top };
    const RECT whole = { 0, 0, size.cx, size.cy };
    const bool same = last.left == shown.left && last.top == shown.top && last.right == shown.right && last.bottom == shown.bottom;
    const bool visible = IsWindowVisible(gOverlay) != FALSE;
    bool draws = true;
    if (same && visible) {
        draws = IntersectRect(&dirty, &dirty, &whole) != FALSE;
        info.prcDirty = &dirty;
    }
    if (draws) {
        std::lock_guard<std::mutex> guard(gPixels);
        if (!UpdateLayeredWindowIndirect(gOverlay, &info)) log("[host] the upper layer was not shown (%lu)\n", GetLastError());
    }
    last = shown;
    if (!visible) SetWindowPos(gOverlay, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void watch_presses(bool on) {
    RAWINPUTDEVICE mouse = { 0x01, 0x02, static_cast<DWORD>(on ? RIDEV_INPUTSINK : RIDEV_REMOVE), on ? gOverlay : nullptr };
    RegisterRawInputDevices(&mouse, 1, sizeof(mouse));
}

void raw_input(LPARAM l) {
    RAWINPUT input;
    UINT size = sizeof(input);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) return;
    if (input.header.dwType != RIM_TYPEMOUSE) return;
    if (!(input.data.mouse.usButtonFlags & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN))) return;
    POINT at;
    if (GetCursorPos(&at) && !is_our_window(WindowFromPoint(at))) press_elsewhere();
}

void grab(bool on) {
    if (on) {
        HWND front = GetForegroundWindow();
        if (front && !is_our_window(front)) gPrevious = front;
        gGrabbed = true;
        allow_foreground();
        SetForegroundWindow(gOverlay);
        SetFocus(gOverlay);
        return;
    }
    gGrabbed = false;
    HWND previous = gPrevious;
    if (GetForegroundWindow() == gOverlay && previous && IsWindow(previous)) SetForegroundWindow(previous);
}

// Another size that stays (a game's own while it runs does not count): made
// new for it.
void follow_screen_size() {
    static int ticks = 0;
    const int width = GetSystemMetrics(SM_CXSCREEN), height = GetSystemMetrics(SM_CYSCREEN);
    if ((width == gWidth && height == gHeight) || front_is_fullscreen()) ticks = 0;
    else if (++ticks == 3) std::thread(restart).detach();
}

LRESULT CALLBACK window_procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == gTaskbarCreated && gTaskbarCreated && window == gBar) {   // Explorer started again
        if (gTaken) {
            taskbar_message(ABM_SETSTATE, ABS_AUTOHIDE);
            hide_taskbars();
            keep_space();
        }
        return 0;
    }
    if (window == gOverlay || window == gDesktop) {
        if (pointer_message(window, message, w, l)) return 0;
    }
    switch (message) {
    case kShow: show(); return 0;
    case kPopups: watch_presses(w != 0); return 0;
    case kGrab: grab(w != 0); return 0;
    case WM_INPUT: raw_input(l); break;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT:
        if (window == gDesktop) {
            PAINTSTRUCT paint;
            HDC dc = BeginPaint(window, &paint);
            const RECT& r = paint.rcPaint;
            std::lock_guard<std::mutex> guard(gPixels);
            BitBlt(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, gDesktopDc, r.left, r.top, SRCCOPY);
            EndPaint(window, &paint);
            return 0;
        }
        break;
    case WM_WINDOWPOSCHANGING:
        if (window == gDesktop) {   // always under everything
            auto* place = reinterpret_cast<WINDOWPOS*>(l);
            place->hwndInsertAfter = HWND_BOTTOM;
            place->flags &= ~static_cast<UINT>(SWP_NOZORDER);
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (window == gOverlay && LOWORD(w) == WA_INACTIVE && gGrabbed.exchange(false)) press_elsewhere();
        return 0;
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        if (window == gOverlay) {
            key_message(window, message, w, l);
            return 0;
        }
        break;
    case WM_SYSCHAR: case WM_CLOSE: return 0;
    case WM_HOTKEY: std::thread(quit).detach(); return 0;
    case WM_TIMER:
        if (gTaken) hide_taskbars();
        follow_screen_size();
        return 0;
    case WM_ENDSESSION:
        if (window == gBar && w) shell_give_back();
        return 0;
    default: break;
    }
    return DefWindowProcW(window, message, w, l);
}

HDC make_pixels(std::uint32_t** bits) {
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = gWidth;
    info.bmiHeader.biHeight = -gHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    void* memory = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &memory, nullptr, 0);
    if (!bitmap) return nullptr;
    SelectObject(dc, bitmap);
    *bits = static_cast<std::uint32_t*>(memory);
    return dc;
}

void window_loop(HANDLE ready) {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW kind = {};
    kind.lpfnWndProc = window_procedure;
    kind.hInstance = instance;
    kind.lpszClassName = L"ZandexDesktop";
    RegisterClassW(&kind);
    gTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    const DWORD quiet = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    gDesktop = CreateWindowExW(quiet, kind.lpszClassName, L"Zandex desktop", WS_POPUP, 0, 0, gWidth, gHeight, nullptr, nullptr, instance, nullptr);
    gOverlay = CreateWindowExW(quiet | WS_EX_TOPMOST | WS_EX_LAYERED, kind.lpszClassName, L"Zandex", WS_POPUP, 0, 0, gWidth, gHeight,
                               nullptr, nullptr, instance, nullptr);
    gBar = CreateWindowExW(quiet, kind.lpszClassName, L"Zandex taskbar", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    if (gBar) {
        RegisterHotKey(gBar, 1, MOD_CONTROL | MOD_ALT | MOD_WIN | MOD_NOREPEAT, 'Q');
        SetTimer(gBar, kWatchTimer, 500, nullptr);
    }
    SetEvent(ready);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

}  // namespace

Size screen_size() {
    static const Size size = { GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    return size;
}

bool overlay_start(int width, int height) {
    gWidth = width;
    gHeight = height;
    gDesktopDc = make_pixels(&gDesktopBits);
    gOverlayDc = make_pixels(&gOverlayBits);
    if (!gDesktopDc || !gOverlayDc) return false;
    if (gOptions.snapshot) return true;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread(window_loop, ready).detach();
    WaitForSingleObject(ready, INFINITE);
    CloseHandle(ready);
    if (!gDesktop || !gOverlay || !gBar) return false;
    std::thread(key_loop).detach();
    return true;
}

std::uint32_t* desktop_pixels() { return gDesktopBits; }
std::uint32_t* overlay_pixels() { return gOverlayBits; }
void lock_pixels() { gPixels.lock(); }
void unlock_pixels() { gPixels.unlock(); }

void show_layers(const Area& changed, const Area& shown, bool popupsOpen) {
    if (gOptions.snapshot) return;
    static bool first = true;
    if (first) {   // the first picture is there: now the real screen may change
        first = false;
        ShowWindow(gDesktop, SW_SHOWNA);
        if (!gOptions.keepTaskbar) shell_take_over();
    }
    if (gPopupsOpen.exchange(popupsOpen) != popupsOpen) PostMessageW(gOverlay, kPopups, popupsOpen, 0);
    std::lock_guard<std::mutex> guard(gShowLock);
    gChanged = unite(gChanged, changed);
    gShown = shown;
    if (!gShowPosted) gShowPosted = PostMessageW(gOverlay, kShow, 0, 0) != FALSE;
}

void grab_keyboard(bool on) {
    if (gOverlay) PostMessageW(gOverlay, kGrab, on, 0);
}

void* overlay_window() { return gOverlay; }

bool is_our_window(void* window) {
    // (our file dialog is one like any other)
    return window && (window == gOverlay || window == gDesktop || window == gBar);
}

void* previous_foreground() { return gPrevious; }

void press(int x, int y, bool right) {
    post_pointer(std::PointerEventAction::Move, 0, x, y);
    post_pointer(std::PointerEventAction::Button, right ? 2 : 1, x, y);
    post_pointer(std::PointerEventAction::Button, 0, x, y);
}

void type_text(const std::string& text) {
    for (const char c : text) {
        const std::uint16_t code = c >= 'a' && c <= 'z' ? static_cast<std::uint16_t>(std::KeyA + (c - 'a')) : std::KeySpace;
        post_key(std::KeyEventAction::Press, code, 0, std::string(1, c));
        post_key(std::KeyEventAction::Release, code, 0);
    }
}

void shell_take_over() {
    // The file outlives a crash: it then says how the taskbar was before.
    if (GetFileAttributesW(state_file().c_str()) == INVALID_FILE_ATTRIBUTES) {
        const char digit = static_cast<char>('0' + (taskbar_message(ABM_GETSTATE) & 3));
        HANDLE file = CreateFileW(state_file().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD written = 0;
        const bool kept = file != INVALID_HANDLE_VALUE && WriteFile(file, &digit, 1, &written, nullptr);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (!kept) {
            log("[host] Windows' taskbar stays: its state could not be saved\n");
            return;
        }
    }
    wchar_t self[1024];
    GetModuleFileNameW(nullptr, self, 1024);
    std::wstring command = L"\"" + std::wstring(self) + L"\" --restore-when " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW start = {};
    start.cb = sizeof(start);
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &start, &process)) {
        log("[host] Windows' taskbar stays: nothing would bring it back after a crash\n");
        DeleteFileW(state_file().c_str());
        return;
    }
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    gTaken = true;
    taskbar_message(ABM_SETSTATE, ABS_AUTOHIDE);
    hide_taskbars();
    keep_space();
    log("[host] the taskbar is ours\n");
}

void shell_give_back() {
    if (!gTaken.exchange(false)) return;
    APPBARDATA data = {};
    data.cbSize = sizeof(data);
    data.hWnd = gBar;
    SHAppBarMessage(ABM_REMOVE, &data);
    restore_from_file();
    log("[host] the taskbar is Windows' again\n");
}

bool shell_restore_when(unsigned long pid) {
    if (HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
        WaitForSingleObject(process, INFINITE);
        CloseHandle(process);
    }
    if (GetFileAttributesW(state_file().c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    restore_from_file();
    return true;
}

}  // namespace host
