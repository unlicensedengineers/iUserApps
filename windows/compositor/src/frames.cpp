// Zandex title bars on the programs' windows. Each lies over the bar Windows
// draws, as a window of ours just above the program's own in the order; the
// program's window itself is not changed, so nothing has to be put back.
// Windows without a bar of Windows' (Chrome's, Discord's) keep the one they
// draw; with desktop.frames=all they get ours on top of it.
#include "host.hpp"

#include <windows.h>
#include <windowsx.h>

#include <dwmapi.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <thread>

namespace host {

namespace {

constexpr wchar_t kClass[] = L"ZandexFrame";
constexpr UINT kDrawn = WM_APP + 1;
constexpr UINT_PTR kSweep = 1, kDrag = 2;
constexpr int kEdge = 5, kCorner = 14;        // where the bar's top resizes
constexpr ULONGLONG kSettleMs = 180;          // Windows' own opening and restoring takes that long
constexpr UINT kSystemMenu = 0x0313;          // what the taskbar sends for a window's menu

struct Frame {
    HWND bar = nullptr;
    FrameLook look;
    int x = 0, y = 0;
    ULONGLONG since = 0;                      // when the window came (back) on the screen
    int misplaced = 0;                        // tries in a row that left it out of order
    bool fresh = false;                       // `pixels` are not on the screen yet
    int width = 0, height = 0;                // of the pixels
    std::vector<std::uint32_t> pixels;
};

std::mutex gLock;                             // the map and what is in it; the windows are the thread's own
std::map<HWND, Frame> gFrames;
HWND gKeeper = nullptr;                       // has the timers, and hears of new pictures
bool gAll = false;

struct Drag {
    HWND target = nullptr;
    int part = 0;                             // HTCAPTION, HTTOP...
    POINT from = {};
    RECT start = {};
    int ticks = 0, over = 0;
    bool ours = false;                        // the program did not take it: we move the window
};
Drag gDrag;

struct Press {
    HWND bar = nullptr;
    int control = kFrameNone;
    POINT at = {};
};
Press gPress;

bool native_bar(HWND window) {
    wchar_t name[64] = {};
    GetClassNameW(window, name, 64);
    return !lstrcmpW(name, L"CabinetWClass");   // Explorer: Windows' bar, though it is in its client area
}

bool measure(HWND window, Frame* out) {
    if (!IsWindowVisible(window) || IsIconic(window) || is_our_window(window)) return false;
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE), extended = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if ((style & WS_CAPTION) != WS_CAPTION || (style & WS_CHILD) || (extended & WS_EX_TOOLWINDOW)) return false;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return false;
    RECT frame = {};
    if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) && !GetWindowRect(window, &frame)) return false;
    TITLEBARINFO title = {};
    title.cbSize = sizeof(title);
    if (!GetTitleBarInfo(window, &title)) return false;
    POINT client = {};
    ClientToScreen(window, &client);
    const int caption = title.rcTitleBar.bottom - frame.top, width = frame.right - frame.left;
    const bool zoomed = IsZoomed(window) != FALSE;
    if (width < 120) return false;

    int covered = caption;                    // how much of the window the bar lies over
    if ((client.y < frame.top + 15 || client.y < title.rcTitleBar.bottom - 2) && !native_bar(window)) {
        if (!gAll || zoomed) return false;    // (its own bar; Windows may know of none)
        covered = 0;
    } else if (caption < 15 || caption > 100) {
        return false;
    }
    FrameLook& look = out->look;
    look.id = reinterpret_cast<std::uint64_t>(window);
    look.width = width;
    look.height = zoomed ? caption : std::max(kFrameHeight, covered);
    look.maximized = zoomed;
    look.canMaximize = (style & WS_MAXIMIZEBOX) != 0;
    look.canMinimize = (style & WS_MINIMIZEBOX) != 0;
    look.canResize = (style & WS_THICKFRAME) != 0 && !zoomed;
    HWND front = GetForegroundWindow();
    if (front && is_our_window(front)) front = static_cast<HWND>(previous_foreground());
    look.focused = front == window;
    wchar_t text[256] = {};
    GetWindowTextW(window, text, 256);
    look.title = narrow(text);
    out->x = frame.left;
    out->y = frame.top + covered - look.height;
    return true;
}

bool topmost(HWND window) { return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; }

// The bar just above its window: under whatever is over that.
void put_in_order(HWND window, Frame& frame) {
    HWND above = GetWindow(window, GW_HWNDPREV);
    if (above == frame.bar) {
        frame.misplaced = 0;
        return;
    }
    if (frame.misplaced > 5) return;          // (the sweep every 2 s tries again)
    ++frame.misplaced;
    constexpr UINT kOrder = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING;
    const bool top = topmost(window);
    if (topmost(frame.bar) != top) SetWindowPos(frame.bar, top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, kOrder);
    above = GetWindow(window, GW_HWNDPREV);
    if (above == frame.bar) return;
    SetWindowPos(frame.bar, above && topmost(above) == top ? above : top ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0, kOrder);
}

void put_pixels(Frame& frame) {
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = frame.width;
    info.bmiHeader.biHeight = -frame.height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    void* memory = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &memory, nullptr, 0);
    if (bitmap) {
        std::copy(frame.pixels.begin(), frame.pixels.end(), static_cast<std::uint32_t*>(memory));
        HGDIOBJ old = SelectObject(dc, bitmap);
        POINT at = { frame.x, frame.y }, from = {};
        SIZE size = { frame.width, frame.height };
        BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        if (UpdateLayeredWindow(frame.bar, nullptr, &at, &size, dc, &from, 0, &blend, ULW_ALPHA)) frame.fresh = false;
        SelectObject(dc, old);
        DeleteObject(bitmap);
    }
    DeleteDC(dc);
}

void sweep_soon(UINT ms) { SetTimer(gKeeper, kSweep, ms, nullptr); }

void drop(std::map<HWND, Frame>::iterator at) {
    if (gPress.bar == at->second.bar) gPress = {};
    if (at->second.bar) DestroyWindow(at->second.bar);
    gFrames.erase(at);
}

// One window's bar as the window is now. The lock is held.
bool follow(HWND window) {
    Frame now;
    const auto found = gFrames.find(window);
    if (!measure(window, &now)) {
        if (found != gFrames.end()) drop(found);
        return false;
    }
    if (found == gFrames.end()) {
        // A program with more rights than ours takes no messages from us: its bar would do nothing.
        SetLastError(0);
        if (!PostMessageW(window, WM_NULL, 0, 0) && GetLastError() == ERROR_ACCESS_DENIED) return false;
        Frame& frame = gFrames[window];
        frame.look = now.look;
        frame.x = now.x;
        frame.y = now.y;
        frame.since = GetTickCount64();
        if (gOptions.snapshot) return true;
        frame.bar = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"", WS_POPUP, now.x, now.y, now.look.width,
                                    now.look.height, nullptr, nullptr, GetModuleHandleW(nullptr), window);
        sweep_soon(static_cast<UINT>(kSettleMs) + 10);
        return true;
    }
    Frame& frame = found->second;
    now.look.hover = frame.look.hover;
    now.look.pressed = frame.look.pressed;
    const bool changed = !(now.look == frame.look), moved = now.x != frame.x || now.y != frame.y;
    frame.look = now.look;
    frame.x = now.x;
    frame.y = now.y;
    if (frame.fresh) put_pixels(frame);
    else if (moved) SetWindowPos(frame.bar, nullptr, now.x, now.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (IsWindowVisible(frame.bar)) put_in_order(window, frame);
    else if (!frame.pixels.empty() && GetTickCount64() - frame.since >= kSettleMs) {
        put_in_order(window, frame);
        ShowWindow(frame.bar, SW_SHOWNA);
    }
    return changed;
}

BOOL CALLBACK collect(HWND window, LPARAM context) {
    reinterpret_cast<std::vector<HWND>*>(context)->push_back(window);
    return TRUE;
}

void sweep() {
    std::vector<HWND> all;
    EnumWindows(collect, reinterpret_cast<LPARAM>(&all));
    std::string which;
    gAll = setting_get("desktop.frames", &which) && which == "all";
    bool changed = false, waiting = false;
    {
        std::lock_guard<std::mutex> guard(gLock);
        for (auto at = gFrames.begin(); at != gFrames.end();) {
            const auto next = std::next(at);
            if (!IsWindow(at->first)) drop(at);
            at = next;
        }
        for (HWND window : all) changed |= follow(window);
        for (const auto& [window, frame] : gFrames) waiting |= frame.bar && !IsWindowVisible(frame.bar);
    }
    if (changed) wake();
    if (gKeeper) sweep_soon(waiting ? 60 : 2000);
}

void CALLBACK something_happened(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child, DWORD, DWORD) {
    if (!window || (event >= EVENT_OBJECT_CREATE && (object != OBJID_WINDOW || child != CHILDID_SELF))) return;
    bool known, changed = false;
    {
        std::lock_guard<std::mutex> guard(gLock);
        const auto at = gFrames.find(window);
        known = at != gFrames.end();
        if (known) {
            at->second.misplaced = 0;
            changed = follow(window);
        }
    }
    if (changed) wake();
    if (event == EVENT_OBJECT_LOCATIONCHANGE && (known || GetAncestor(window, GA_ROOT) != window)) return;
    wchar_t name[32] = {};
    GetClassNameW(window, name, 32);
    if (lstrcmpW(name, kClass)) sweep_soon(20);   // (our own bars' coming and going is no news)
}

// ---- the pointer ----

HWND target_of(HWND bar) { return reinterpret_cast<HWND>(GetWindowLongPtrW(bar, GWLP_USERDATA)); }

FrameLook look_of(HWND target) {
    std::lock_guard<std::mutex> guard(gLock);
    const auto at = gFrames.find(target);
    return at == gFrames.end() ? FrameLook {} : at->second.look;
}

void point_at(HWND target, int hover, int pressed) {
    {
        std::lock_guard<std::mutex> guard(gLock);
        const auto at = gFrames.find(target);
        if (at == gFrames.end() || (at->second.look.hover == hover && at->second.look.pressed == pressed)) return;
        at->second.look.hover = hover;
        at->second.look.pressed = pressed;
    }
    wake();
}

int edge_at(const FrameLook& look, int x, int y) {
    if (!look.canResize || y >= kEdge) return HTCAPTION;
    return x < kCorner ? HTTOPLEFT : x >= look.width - kCorner ? HTTOPRIGHT : HTTOP;
}

void to_front(HWND target) {
    allow_foreground();
    HWND front = GetLastActivePopup(target);
    SetForegroundWindow(front && IsWindowVisible(front) ? front : target);
}

bool button_down() { return (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0; }

// The window's own program moves or sizes it, as if its bar had been
// pressed, so Windows' snapping works. Watched by the timer below.
void start_drag(HWND target, int part, POINT from) {
    ReleaseCapture();
    gPress = {};
    gDrag = {};
    gDrag.target = target;
    gDrag.part = part;
    gDrag.from = from;
    GetWindowRect(target, &gDrag.start);
    // (WM_NCLBUTTONDOWN would do, after half a second of waiting for a move)
    const WPARAM command = part == HTCAPTION ? SC_MOVE | HTCAPTION : SC_SIZE | (part - HTLEFT + WMSZ_LEFT);
    PostMessageW(target, WM_SYSCOMMAND, command, MAKELPARAM(from.x, from.y));
    SetTimer(gKeeper, kDrag, 15, nullptr);
}

void watch_drag() {
    Drag& drag = gDrag;
    GUITHREADINFO info = {};
    info.cbSize = sizeof(info);
    const bool taken = GetGUIThreadInfo(GetWindowThreadProcessId(drag.target, nullptr), &info) && (info.flags & GUI_INMOVESIZE);
    ++drag.ticks;
    POINT at = {};
    GetCursorPos(&at);
    if (!IsWindow(drag.target)) drag.over = 1000;
    else if (!button_down()) {
        // Let go before the program was at it: it would go on without a button.
        if (taken && ++drag.over % 4 == 0) PostMessageW(drag.target, WM_LBUTTONUP, 0, MAKELPARAM(at.x, at.y));
        else if (!taken) ++drag.over;
    } else if (taken) {
        drag.ours = false;
    } else if (drag.ticks > 20 && !IsZoomed(drag.target)) {
        drag.ours = true;
    }
    if (drag.ours && button_down()) {
        const int dx = at.x - drag.from.x, dy = at.y - drag.from.y;
        RECT r = drag.start;
        if (drag.part == HTCAPTION) {
            OffsetRect(&r, dx, dy);
        } else {
            r.top = std::min<LONG>(r.top + dy, r.bottom - 60);
            if (drag.part == HTTOPLEFT) r.left = std::min<LONG>(r.left + dx, r.right - 160);
            if (drag.part == HTTOPRIGHT) r.right = std::max<LONG>(r.right + dx, r.left + 160);
        }
        SetWindowPos(drag.target, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS | (drag.part == HTCAPTION ? SWP_NOSIZE : 0));
    }
    if (drag.over > 60) {
        KillTimer(gKeeper, kDrag);
        drag = {};
    }
}

void act(HWND target, int control, const FrameLook& look) {
    if (control == kFrameClose) PostMessageW(target, WM_SYSCOMMAND, SC_CLOSE, 0);
    else if (control == kFrameMinimize) PostMessageW(target, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    else if (control == kFrameMaximize) PostMessageW(target, WM_SYSCOMMAND, look.maximized ? SC_RESTORE : SC_MAXIMIZE, 0);
}

LRESULT CALLBACK bar_procedure(HWND bar, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCCREATE) {
        SetWindowLongPtrW(bar, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(l)->lpCreateParams));
        return TRUE;
    }
    HWND target = target_of(bar);
    POINT at = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
    switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_SETCURSOR: {
        GetCursorPos(&at);
        ScreenToClient(bar, &at);
        const FrameLook look = look_of(target);
        const int part = look.control_at(at.x, at.y) == kFrameNone || at.y < 2 ? edge_at(look, at.x, at.y) : HTCAPTION;
        SetCursor(LoadCursorW(nullptr, part == HTTOP ? IDC_SIZENS : part == HTTOPLEFT ? IDC_SIZENWSE : part == HTTOPRIGHT ? IDC_SIZENESW : IDC_ARROW));
        return TRUE;
    }
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, bar, 0 };
        TrackMouseEvent(&track);
        const int control = look_of(target).control_at(at.x, at.y);
        if (gPress.bar == bar && gPress.control == kFrameNone &&
            (std::abs(at.x - gPress.at.x) > GetSystemMetrics(SM_CXDRAG) || std::abs(at.y - gPress.at.y) > GetSystemMetrics(SM_CYDRAG))) {
            POINT from = gPress.at;
            ClientToScreen(bar, &from);
            start_drag(target, HTCAPTION, from);
            return 0;
        }
        const int pressed = gPress.bar == bar ? gPress.control : kFrameNone;
        point_at(target, pressed == kFrameNone || pressed == control ? control : kFrameNone, pressed);
        return 0;
    }
    case WM_MOUSELEAVE: point_at(target, kFrameNone, kFrameNone); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        const FrameLook look = look_of(target);
        const int control = look.control_at(at.x, at.y);
        to_front(target);
        if (control == kFrameNone || at.y < 2) {
            const int part = edge_at(look, at.x, at.y);
            if (part != HTCAPTION) {
                ClientToScreen(bar, &at);
                start_drag(target, part, at);
                return 0;
            }
            if (message == WM_LBUTTONDBLCLK) {
                if (look.canMaximize) act(target, kFrameMaximize, look);
                return 0;
            }
        }
        gPress = { bar, control, at };
        SetCapture(bar);
        point_at(target, control, control);
        return 0;
    }
    case WM_LBUTTONUP: {
        const Press press = gPress;
        gPress = {};
        if (GetCapture() == bar) ReleaseCapture();
        const FrameLook look = look_of(target);
        const int control = look.control_at(at.x, at.y);
        point_at(target, control, kFrameNone);
        if (press.bar == bar && press.control != kFrameNone && press.control == control) act(target, control, look);
        return 0;
    }
    case WM_RBUTTONUP:
        if (look_of(target).control_at(at.x, at.y) != kFrameNone) return 0;
        ClientToScreen(bar, &at);
        to_front(target);
        PostMessageW(target, kSystemMenu, 0, MAKELPARAM(at.x, at.y));
        return 0;
    case WM_CLOSE: return 0;
    default: return DefWindowProcW(bar, message, w, l);
    }
}

LRESULT CALLBACK keeper_procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_TIMER && w == kSweep) {
        sweep();
        return 0;
    }
    if (message == WM_TIMER && w == kDrag) {
        watch_drag();
        return 0;
    }
    if (message == kDrawn) {
        std::lock_guard<std::mutex> guard(gLock);
        const HWND target = reinterpret_cast<HWND>(l);
        if (gFrames.count(target)) follow(target);
        return 0;
    }
    return DefWindowProcW(window, message, w, l);
}

void run() {
    WNDCLASSW kind = {};
    kind.style = CS_DBLCLKS;
    kind.lpfnWndProc = bar_procedure;
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.lpszClassName = kClass;
    RegisterClassW(&kind);
    kind.lpfnWndProc = keeper_procedure;
    kind.lpszClassName = L"ZandexFrames";
    RegisterClassW(&kind);
    gKeeper = CreateWindowExW(0, kind.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, kind.hInstance, nullptr);
    if (!gKeeper) {
        log("[host] no window frames (%lu)\n", GetLastError());
        return;
    }
    const auto hook = [](DWORD first, DWORD last) {
        SetWinEventHook(first, last, nullptr, something_happened, 0, 0, WINEVENT_OUTOFCONTEXT);
    };
    hook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
    hook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND);
    hook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
    hook(EVENT_OBJECT_CREATE, EVENT_OBJECT_REORDER);
    hook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_NAMECHANGE);
    hook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED);
    sweep();
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
}

}  // namespace

void frames_start() {
    if (gOptions.snapshot) sweep();
    else std::thread(run).detach();
}

std::vector<FrameLook> frame_looks() {
    std::lock_guard<std::mutex> guard(gLock);
    std::vector<FrameLook> out;
    for (const auto& [window, frame] : gFrames) out.push_back(frame.look);
    return out;
}

void frame_drawn(const FrameLook& look, std::vector<std::uint32_t> pixels) {
    const HWND target = reinterpret_cast<HWND>(look.id);
    {
        std::lock_guard<std::mutex> guard(gLock);
        const auto at = gFrames.find(target);
        if (at == gFrames.end()) return;
        at->second.width = look.width;
        at->second.height = look.height;
        at->second.pixels = std::move(pixels);
        at->second.fresh = true;
    }
    if (gKeeper) PostMessageW(gKeeper, kDrawn, 0, reinterpret_cast<LPARAM>(target));
}

void frames_into(Pixels& picture) {
    std::lock_guard<std::mutex> guard(gLock);
    for (const auto& [window, frame] : gFrames) {
        for (int y = 0; y < frame.height; ++y) {
            for (int x = 0; x < frame.width; ++x) {
                const int px = frame.x + x, py = frame.y + y;
                if (px < 0 || py < 0 || px >= picture.width || py >= picture.height) continue;
                std::uint32_t& under = picture.data[static_cast<std::size_t>(py) * picture.width + px];
                under = blend_over(under, frame.pixels[static_cast<std::size_t>(y) * frame.width + x]);
            }
        }
    }
}

}  // namespace host
