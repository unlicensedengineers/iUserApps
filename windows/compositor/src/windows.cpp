// The programs' windows as the compositor's list: those Alt+Tab would show,
// each under the number it got when it appeared.
#include "host.hpp"

#include <windows.h>

#include <dwmapi.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <thread>

namespace host {

namespace {

struct Known {
    std::uint64_t id = 0;
    DWORD pid = 0;
    std::wstring program;    // its file's name: "chrome.exe"
    std::wstring package;    // a Store app's id
    bool own = false;        // one of Zandex's apps
    bool iconAsked = false;
    Pixels icon;
};

std::mutex gLock;
std::map<HWND, Known> gKnown;
std::vector<std::WindowInfo> gList;   // bottom to top
std::uint64_t gNextId = 1;
UINT_PTR gTimer = 0;

std::wstring class_of(HWND window) {
    wchar_t name[128] = {};
    GetClassNameW(window, name, 128);
    return name;
}

bool cloaked(HWND window) {
    DWORD value = 0;
    return SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &value, sizeof(value))) && value != 0;
}

bool listed(HWND window) {
    if (!IsWindowVisible(window) || is_our_window(window)) return false;
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (!(style & WS_EX_APPWINDOW)) {
        if (GetWindow(window, GW_OWNER) || (style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))) return false;
    }
    if (GetWindowTextLengthW(window) == 0 || cloaked(window)) return false;
    const std::wstring name = class_of(window);
    return name != L"Progman" && name != L"WorkerW" && name != L"Windows.UI.Core.CoreWindow" && name != L"Shell_TrayWnd";
}

std::wstring program_of(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    wchar_t path[1024] = {};
    DWORD size = 1024;
    if (!QueryFullProcessImageNameW(process, 0, path, &size)) path[0] = L'\0';
    CloseHandle(process);
    return path;
}

std::wstring file_name(const std::wstring& path) { return path.substr(path.find_last_of(L'\\') + 1); }

std::wstring package_of(HWND window) {
    IPropertyStore* store = nullptr;
    if (FAILED(SHGetPropertyStoreForWindow(window, IID_PPV_ARGS(&store)))) return {};
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring out;
    if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &value)) && value.vt == VT_LPWSTR) out = value.pwszVal;
    PropVariantClear(&value);
    store->Release();
    return out;
}

bool ends_with(const std::string& text, const std::string& ending) {
    return text.size() >= ending.size() && text.compare(text.size() - ending.size(), ending.size(), ending) == 0;
}

void cut(std::string& text, std::size_t most) {
    if (text.size() <= most) return;
    while (most > 0 && (static_cast<unsigned char>(text[most]) & 0xc0) == 0x80) --most;   // (whole characters)
    text.resize(most);
}

// The taskbar finds an app's windows by "... - NAME": the pinned programs'
// windows get their slot's name, no other window keeps one.
std::string title_for(HWND window, const Known& known) {
    wchar_t buffer[256] = {};
    GetWindowTextW(window, buffer, 256);
    std::string title = narrow(buffer);
    if (known.own) {
        cut(title, 63);
        return title;
    }
    const std::wstring name = class_of(window);
    std::string slot;
    const auto package = [&](const wchar_t* part) { return known.package.find(part) != std::wstring::npos; };
    static const std::wstring browser = file_name(browser_program());
    if (!browser.empty() && same_text(known.program, browser)) slot = browser_name();
    else if (name == L"CabinetWClass" && !own_app("Files")) slot = "Files";
    else if ((name == L"CASCADIA_HOSTING_WINDOW_CLASS" || name == L"ConsoleWindowClass" || name == L"mintty") && !own_app("Terminal")) slot = "Terminal";
    else if (package(L"immersivecontrolpanel")) slot = "Settings";
    else if (package(L"WindowsStore")) slot = "Store";
    else if (same_text(known.program, L"Spotify.exe") && !own_app("Music")) slot = "Music";
    if (!slot.empty()) {
        const std::string ending = " - " + slot;
        if (ends_with(title, ending)) title.resize(title.size() - ending.size());
        cut(title, 63 - ending.size());
        return title + ending;
    }
    cut(title, 62);
    for (const std::string& pinned : { browser_name(), std::string("Files"), std::string("Terminal"), std::string("Settings"),
                                       std::string("Store"), std::string("Music"), std::string("Browser") }) {
        if (title == pinned || ends_with(title, " - " + pinned)) return title + " ";
    }
    return title;
}

bool covers_screen(HWND window, const RECT& frame) {
    const Size screen = screen_size();
    if (frame.left > 0 || frame.top > 0 || frame.right < screen.width || frame.bottom < screen.height) return false;
    return !(IsZoomed(window) && (GetWindowLongPtrW(window, GWL_STYLE) & WS_CAPTION) == WS_CAPTION);
}

BOOL CALLBACK collect(HWND window, LPARAM context) {
    reinterpret_cast<std::vector<HWND>*>(context)->push_back(window);
    return TRUE;
}

void refresh() {
    std::vector<HWND> all;
    EnumWindows(collect, reinterpret_cast<LPARAM>(&all));   // top to bottom
    std::reverse(all.begin(), all.end());
    all.erase(std::remove_if(all.begin(), all.end(), [](HWND w) { return !listed(w); }), all.end());

    HWND front = GetForegroundWindow();
    if (front && is_our_window(front)) front = static_cast<HWND>(previous_foreground());
    const HWND frontOwner = front ? GetAncestor(front, GA_ROOTOWNER) : nullptr;
    const HMONITOR primary = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    std::stable_partition(all.begin(), all.end(),
                          [&](HWND w) { return MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST) != primary; });
    if (all.size() > 64) all.erase(all.begin(), all.end() - 64);

    std::vector<std::WindowInfo> list;
    std::vector<HWND> iconless;
    for (HWND window : all) {
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        Known known;
        bool fresh;
        {
            std::lock_guard<std::mutex> guard(gLock);
            const auto found = gKnown.find(window);
            fresh = found == gKnown.end() || found->second.pid != pid;
            if (!fresh) known = found->second;
        }
        if (fresh) {
            known = {};
            known.pid = pid;
            const std::wstring path = program_of(pid);
            known.program = file_name(path);
            known.own = !programs_dir().empty() && same_text(path.substr(0, path.size() - known.program.size()), programs_dir());
            known.iconAsked = known.own;   // (the compositor has theirs)
            known.package = package_of(window);
            std::lock_guard<std::mutex> guard(gLock);
            known.id = gNextId++;
            gKnown[window] = known;
        }
        if (!known.iconAsked) iconless.push_back(window);

        std::WindowInfo info = {};
        RECT frame = {};
        if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) GetWindowRect(window, &frame);
        info.id = known.id;
        info.ownerPID = pid;
        info.x = frame.left;
        info.y = frame.top;
        info.width = frame.right - frame.left - 2;      // (the frame the compositor would draw)
        info.height = frame.bottom - frame.top - 41;
        info.zOrder = static_cast<std::uint32_t>(list.size() + 1);
        if (window == front || window == frontOwner) info.state |= std::WindowStateFocused;
        if (IsIconic(window)) info.state |= std::WindowStateMinimized;
        if (IsZoomed(window)) info.state |= std::WindowStateMaximized;
        if (!IsIconic(window) && covers_screen(window, frame)) info.state |= std::WindowStateFullscreen;
        title_for(window, known).copy(info.title, sizeof(info.title) - 1);
        list.push_back(info);
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> guard(gLock);
        changed = list.size() != gList.size();
        for (std::size_t i = 0; !changed && i < list.size(); ++i) {
            changed = list[i].id != gList[i].id || list[i].state != gList[i].state ||
                      std::string(list[i].title) != gList[i].title;
        }
        gList = std::move(list);
        for (auto at = gKnown.begin(); at != gKnown.end();) at = IsWindow(at->first) ? std::next(at) : gKnown.erase(at);
    }
    if (changed) wake();
    // Icons last: a program that hangs holds nothing else up.
    for (HWND window : iconless) {
        Pixels pixels;
        std::wstring package;
        {
            std::lock_guard<std::mutex> guard(gLock);
            package = gKnown[window].package;
        }
        bool have = false;
        const std::wstring name = class_of(window);
        if (name == L"ApplicationFrameWindow" && !package.empty()) have = shell_image(L"shell:AppsFolder\\" + package, 40, &pixels);
        HICON icon = nullptr;
        for (const WPARAM kind : { ICON_BIG, ICON_SMALL2, ICON_SMALL }) {
            DWORD_PTR answer = 0;
            if (have || icon) break;
            if (!SendMessageTimeoutW(window, WM_GETICON, kind, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 100, &answer)) break;
            icon = reinterpret_cast<HICON>(answer);
        }
        if (!have && !icon) icon = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICON));
        if (!have && !icon) icon = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICONSM));
        if (!have && icon) have = icon_pixels(icon, 32, &pixels);
        if (!have) {
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            const std::wstring path = program_of(pid);
            have = !path.empty() && shell_image(path, 32, &pixels);
        }
        std::lock_guard<std::mutex> guard(gLock);
        Known& known = gKnown[window];
        known.iconAsked = true;
        if (have) known.icon = std::move(pixels);
    }
    if (!iconless.empty()) mark_changed();
}

void CALLBACK something_happened(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child, DWORD, DWORD) {
    if (event >= EVENT_OBJECT_CREATE && (object != OBJID_WINDOW || child != CHILDID_SELF)) return;
    if (event >= EVENT_OBJECT_CREATE && window) {
        const HWND parent = GetAncestor(window, GA_PARENT);
        if (parent && parent != GetDesktopWindow()) return;   // a control (a window just gone has no parent)
    }
    if (!gTimer) gTimer = SetTimer(nullptr, 0, 30, nullptr);   // many come at once
}

void run() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    refresh();
    if (gOptions.snapshot) return;
    const auto hook = [](DWORD first, DWORD last) {
        SetWinEventHook(first, last, nullptr, something_happened, 0, 0, WINEVENT_OUTOFCONTEXT);
    };
    hook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
    hook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
    hook(EVENT_OBJECT_CREATE, EVENT_OBJECT_REORDER);
    hook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_NAMECHANGE);
    hook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED);
    SetTimer(nullptr, 0, 2000, nullptr);   // what no event told
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == WM_TIMER) {
            if (gTimer) KillTimer(nullptr, gTimer);
            gTimer = 0;
            refresh();
            continue;
        }
        DispatchMessageW(&message);
    }
}

HWND handle_of(std::uint64_t id) {
    std::lock_guard<std::mutex> guard(gLock);
    for (const auto& [window, known] : gKnown) {
        if (known.id == id) return window;
    }
    return nullptr;
}

}  // namespace

void windows_start() {
    if (gOptions.snapshot) {
        std::thread(run).join();
        return;
    }
    std::thread(run).detach();
}

std::uint64_t window_list(std::WindowInfo* out, std::uint64_t capacity) {
    std::lock_guard<std::mutex> guard(gLock);
    const std::size_t skip = gList.size() > capacity ? gList.size() - capacity : 0;
    std::copy(gList.begin() + static_cast<std::ptrdiff_t>(skip), gList.end(), out);
    return gList.size() - skip;
}

void window_focus(std::uint64_t id) {
    HWND window = handle_of(id);
    if (!window) return;
    allow_foreground();
    if (IsIconic(window)) ShowWindowAsync(window, SW_RESTORE);
    HWND front = GetLastActivePopup(window);
    SetForegroundWindow(front && IsWindowVisible(front) ? front : window);
}

void window_control(std::uint64_t id, std::WindowControlAction action) {
    HWND window = handle_of(id);
    if (!window) return;
    switch (action) {
    case std::WindowControlAction::Restore: ShowWindowAsync(window, SW_RESTORE); break;
    case std::WindowControlAction::Minimize: ShowWindowAsync(window, SW_MINIMIZE); break;
    case std::WindowControlAction::Maximize: ShowWindowAsync(window, SW_MAXIMIZE); break;
    case std::WindowControlAction::Close: PostMessageW(window, WM_SYSCOMMAND, SC_CLOSE, 0); break;
    default: break;
    }
}

std::uint64_t window_number(std::uint64_t window) {
    std::lock_guard<std::mutex> guard(gLock);
    const auto found = gKnown.find(reinterpret_cast<HWND>(window));
    return found == gKnown.end() ? 0 : found->second.id;
}

bool window_icon(std::uint64_t id, Pixels* out) {
    std::lock_guard<std::mutex> guard(gLock);
    for (const auto& [window, known] : gKnown) {
        if (known.id != id) continue;
        *out = known.icon;
        return known.icon.width > 0;
    }
    return false;
}

}  // namespace host
