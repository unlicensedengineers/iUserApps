// The programs: Windows' own Start menu folder as Zandex's /Apps, a few
// fixed ones under the names the desktop knows (Files, Terminal, Browser
// ...), and how each is started.
#include "host.hpp"

#include <windows.h>

#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include <service_protocol.hpp>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include <stb_image_write.h>

namespace host {

namespace {

template <class T> struct Com {
    T* value = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { if (value) value->Release(); }
    T* operator->() const { return value; }
};

void ready_com() {
    thread_local const HRESULT once = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    (void)once;
}

std::mutex gLock;
std::map<std::string, std::wstring> gOwn;      // Zandex's own apps: "Files" -> its files.exe (apps_start() fills it)
std::set<std::string> gOwnNames;               // and their names
std::map<std::string, std::wstring> gLaunch;   // "/Apps/Paint/run" -> its id in Windows' apps folder

bool starts_with(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }

std::string quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += static_cast<unsigned char>(c) < 32 ? ' ' : c;
    }
    return out + "\"";
}

std::string file_text(const std::wstring& path) {
    std::string text;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return text;
    text.resize(GetFileSize(file, nullptr));
    DWORD got = 0;
    if (!ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &got, nullptr)) got = 0;
    text.resize(got);
    CloseHandle(file);
    return text;
}

struct Bundle {
    const char* folder;
    std::string name;
    const char* icon;          // of the desktop's own set
    const char* description;
    const char* keywords;      // of the JSON array
    std::string window;
};

void add_bundle(const Bundle& bundle) {
    if (own_app(bundle.folder)) return;
    const std::string folder = std::string("/Apps/") + bundle.folder;
    put_virtual(folder + "/icon.svg", file_text(assets_dir() + L"\\icons\\" + wide(bundle.icon) + L".svg"));
    put_virtual(folder + "/run", "");
    put_virtual(folder + "/app.json", "{ \"name\": " + quoted(bundle.name) + ", \"launch\": \"run\", \"icon\": \"icon.svg\", " +
                                          "\"description\": { \"default\": " + quoted(bundle.description) + " }, \"keywords\": [" +
                                          bundle.keywords + "], \"extra\": { \"window\": " + quoted(bundle.window) + " } }\n");
}

// The text after "key": in an app.json of ours.
std::string manifest_text(const std::string& json, const char* key) {
    const std::size_t at = json.find("\"" + std::string(key) + "\":");
    const std::size_t first = at == std::string::npos ? at : json.find('"', json.find(':', at));
    const std::size_t last = first == std::string::npos ? first : json.find('"', first + 1);
    return last == std::string::npos ? "" : json.substr(first + 1, last - first - 1);
}

// Zandex's own apps for Windows (iUserApps' host/), when they are beside us.
void find_own_apps() {
    if (programs_dir().empty()) return;
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((programs_dir() + L"Apps\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring bundle = data.cFileName;
        if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || bundle[0] == L'.') continue;
        const std::string json = file_text(programs_dir() + L"Apps\\" + bundle + L"\\app.json");
        const std::string launch = manifest_text(json, "launch");   // "files.app"
        const std::size_t dot = launch.rfind(".app");
        if (dot == std::string::npos) continue;
        const std::wstring program = programs_dir() + wide(launch.substr(0, dot)) + L".exe";
        if (GetFileAttributesW(program.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        gOwn[narrow(bundle)] = program;
        gOwnNames.insert(manifest_text(json, "name"));
        put_virtual("/Apps/" + narrow(bundle) + "/" + launch, "");
    } while (FindNextFileW(find, &data));
    FindClose(find);
    log("[host] %d of Zandex's own apps\n", static_cast<int>(gOwn.size()));
}

std::wstring association(ASSOCSTR what) {
    wchar_t text[1024] = {};
    DWORD size = 1024;
    return SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, what, L"https", L"open", text, &size)) ? text : L"";
}

bool have_program(const wchar_t* name) {
    wchar_t found[MAX_PATH];
    return SearchPathW(nullptr, name, nullptr, MAX_PATH, found, nullptr) != 0;
}

void open(const std::wstring& what, const std::wstring& arguments = {}, const std::wstring& folder = {},
          const wchar_t* verb = nullptr) {
    ready_com();
    allow_foreground();
    SHELLEXECUTEINFOW info = {};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOASYNC | (verb && !lstrcmpW(verb, L"properties") ? SEE_MASK_INVOKEIDLIST : 0);
    info.lpVerb = verb;
    info.lpFile = what.c_str();
    info.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
    static const std::wstring home = [] {
        wchar_t path[MAX_PATH] = {};
        GetEnvironmentVariableW(L"USERPROFILE", path, MAX_PATH);
        return std::wstring(path);
    }();
    info.lpDirectory = folder.empty() ? home.c_str() : folder.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) log("[host] could not open %s (%lu)\n", narrow(what).c_str(), GetLastError());
}

std::wstring in_quotes(const std::wstring& text) {
    // "C:\" would end in \" and swallow the quote.
    return L"\"" + text + (!text.empty() && text.back() == L'\\' ? L"\\\"" : L"\"");
}

void open_settings(const std::string& page) {
    static const std::map<std::string, const wchar_t*> pages = {
        { "display", L"display" }, { "sound", L"sound" }, { "power", L"powersleep" }, { "storage", L"storagesense" },
        { "clipboard", L"clipboard" }, { "about", L"about" }, { "network", L"network-status" }, { "ethernet", L"network-ethernet" },
        { "wifi", L"network-wifi" }, { "network-advanced", L"network-status" }, { "devices", L"bluetooth" },
        { "bluetooth", L"bluetooth" }, { "background", L"personalization-background" }, { "start", L"personalization-start" },
        { "colors", L"colors" }, { "personalization", L"personalization" }, { "visual-effects", L"easeofaccess-display" },
        { "accessibility", L"easeofaccess-display" }, { "apps", L"appsfeatures" }, { "installed-apps", L"appsfeatures" },
        { "your-info", L"yourinfo" }, { "accounts", L"yourinfo" }, { "sign-in", L"signinoptions" }, { "users", L"otherusers" },
        { "date-time", L"dateandtime" }, { "language", L"regionlanguage" }, { "updates", L"windowsupdate" },
        { "notifications", L"notifications" }, { "privacy", L"privacy" }, { "mouse", L"mousetouchpad" }, { "keyboard", L"typing" },
        { "lock-screen", L"lockscreen" }, { "default-apps", L"defaultapps" }, { "defaults", L"defaultapps" },
    };
    const auto found = pages.find(page);
    open(std::wstring(L"ms-settings:") + (found == pages.end() ? L"" : found->second));
}

// One of Zandex's own, with a file or folder to open.
void open_own(const std::string& bundle, const std::wstring& path = {}, const std::wstring& startIn = {}) {
    allow_foreground();
    std::wstring line = in_quotes(gOwn.at(bundle));
    if (!path.empty()) line += L" " + in_quotes(wide(path_for(path)));
    std::wstring environment;
    if (!startIn.empty()) {   // (ours, and one more)
        wchar_t* block = GetEnvironmentStringsW();
        for (const wchar_t* at = block; *at; at += lstrlenW(at) + 1) environment.append(at, static_cast<std::size_t>(lstrlenW(at)) + 1);
        FreeEnvironmentStringsW(block);
        environment += L"ZANDEX_START_DIR=" + startIn;
        environment.append(2, L'\0');
    }
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION made = {};
    if (!CreateProcessW(gOwn.at(bundle).c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT,
                        environment.empty() ? nullptr : environment.data(), programs_dir().c_str(), &startup, &made)) {
        return log("[host] could not start %s (%lu)\n", bundle.c_str(), GetLastError());
    }
    CloseHandle(made.hThread);
    CloseHandle(made.hProcess);
}

void open_terminal(const std::string& command) {
    const bool newer = have_program(L"wt.exe");
    std::wstring folder;
    const std::string change = "cd '";
    if (command.compare(0, change.size(), change) == 0) {
        const std::size_t end = command.rfind("' && exec bash");
        if (end != std::string::npos) folder = real_path(command.substr(change.size(), end - change.size()));
    } else if (!command.empty()) {
        open(L"cmd.exe", L"/k " + wide(command));
        return;
    }
    if (own_app("Terminal")) open_own("Terminal", {}, folder);
    else if (newer) open(L"wt.exe", folder.empty() ? L"" : L"-d " + in_quotes(folder), folder);
    else open(L"powershell.exe", L"", folder);
}

// A picture for the wallpaper, handed to the compositor as Settings would.
void choose_wallpaper() {
    ready_com();
    allow_foreground();
    Com<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog.value)))) return;
    const COMDLG_FILTERSPEC kinds[] = { { L"Pictures", L"*.png;*.jpg;*.jpeg" } };
    dialog->SetFileTypes(1, kinds);
    dialog->SetTitle(L"Choose a wallpaper");
    if (FAILED(dialog->Show(nullptr))) return;
    Com<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dialog->GetResult(&item.value)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return;
    namespace service = std::services::graphics_compositor;
    service::SetBackgroundRequest request = {};
    request.header.version = service::VERSION;
    request.header.opcode = static_cast<std::uint16_t>(service::Opcode::SetBackground);
    const std::string name = path_for(path);
    CoTaskMemFree(path);
    if (name.empty() || name.size() >= sizeof(request.path)) return;
    std::memcpy(request.path, name.c_str(), name.size() + 1);
    std::IPCMessage message;
    if (std::services::encode_request(&message, request)) post_message(message);
}

void run(const std::vector<std::string>& arguments) {
    std::string program = arguments[0];
    std::string own;           // the bundle, when it is one of Zandex's own
    if (starts_with(program, "/Apps/") && program.size() > 4 && program.compare(program.size() - 4, 4, ".app") == 0) {
        own = program.substr(6, program.find('/', 6) - 6);
        if (!own_app(own)) own.clear();
        else program = "/Apps/" + own + "/run";
    }
    const std::string first = arguments.size() > 1 ? arguments[1] : "";
    const auto file = [&] { return real_path(first); };
    if (program == "/Apps/Files/run") {
        if (first.empty() || first == "/") return own.empty() ? open(L"shell:MyComputerFolder") : open_own(own);
        if (is_trash_path(first) || first.find("/Trash") != std::string::npos) return open(L"shell:RecycleBinFolder");
        const std::wstring path = file();
        const DWORD kind = path.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(path.c_str());
        if (!own.empty()) return open_own(own, kind == INVALID_FILE_ATTRIBUTES ? L"" : path);
        if (kind == INVALID_FILE_ATTRIBUTES) return open(L"explorer.exe");
        if (kind & FILE_ATTRIBUTE_DIRECTORY) return open(path);
        return open(L"explorer.exe", L"/select," + in_quotes(path));
    }
    if (program == "/Apps/Files/open" || program == "/Apps/Files/properties") {
        if (first == "/" || first.empty()) return open(L"control.exe", L"system");
        const std::wstring path = file();
        if (path.empty()) return;
        const DWORD kind = GetFileAttributesW(path.c_str());
        if (program == "/Apps/Files/open" && own_app("Files") && kind != INVALID_FILE_ATTRIBUTES && (kind & FILE_ATTRIBUTE_DIRECTORY)) {
            return open_own("Files", path);
        }
        return open(path, {}, {}, program == "/Apps/Files/open" ? nullptr : L"properties");
    }
    if (program == "/Apps/Terminal/run") return open_terminal(first == "-c" && arguments.size() > 2 ? arguments[2] : "");
    if (!own.empty()) return open_own(own, first.empty() ? L"" : file());
    if (program == "/Apps/Browser/run") {
        std::wstring what = first.empty() ? L"" : first[0] == '/' ? file() : wide(first);
        return open(browser_program(), what.empty() ? L"" : in_quotes(what));
    }
    if (program == "/Apps/Settings/run") return open_settings(first);
    if (program == "/Apps/Store/run") return open(L"ms-windows-store:");
    if (program == "/Apps/Music/run") return open(L"spotify:");
    if (program == "/Apps/Notepad/run") {
        const std::wstring path = first.empty() ? L"" : file();
        return path.empty() ? open(L"notepad.exe") : open(path);
    }
    if (program == "/Apps/TaskManager/run") return open(L"taskmgr.exe");
    if (program == "/Apps/Wallpapers/run") return choose_wallpaper();
    if (program == "/Apps/BackToWindows/run") return quit();
    if (program == "/bin/netcfg") return open_settings("network");
    std::wstring id;
    {
        std::lock_guard<std::mutex> guard(gLock);
        const auto found = gLaunch.find(program);
        if (found != gLaunch.end()) id = found->second;
    }
    if (!id.empty()) return open(L"shell:AppsFolder\\" + id);
    log("[host] nothing here to run %s\n", program.c_str());
}

// ---- pictures ----

bool bitmap_pixels(HBITMAP bitmap, Pixels* out) {
    BITMAP shape = {};
    if (!GetObjectW(bitmap, sizeof(shape), &shape) || shape.bmWidth <= 0) return false;
    out->width = shape.bmWidth;
    out->height = shape.bmHeight < 0 ? -shape.bmHeight : shape.bmHeight;
    out->data.assign(static_cast<std::size_t>(out->width) * out->height, 0);
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = out->width;
    info.bmiHeader.biHeight = -out->height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC screen = GetDC(nullptr);
    const int rows = GetDIBits(screen, bitmap, 0, static_cast<UINT>(out->height), out->data.data(), &info, DIB_RGB_COLORS);
    ReleaseDC(nullptr, screen);
    if (rows != out->height) return false;
    bool seen = false;
    for (std::uint32_t& pixel : out->data) {   // premultiplied -> not
        const std::uint32_t alpha = pixel >> 24;
        if (alpha == 0) { pixel = 0; continue; }
        seen = true;
        if (alpha == 255) continue;
        const auto part = [&](int shift) {
            const std::uint32_t value = ((pixel >> shift) & 0xff) * 255 / alpha;
            return (value > 255 ? 255 : value) << shift;
        };
        pixel = (alpha << 24) | part(16) | part(8) | part(0);
    }
    return seen;
}

void append_bytes(void* context, void* data, int size) {
    static_cast<std::string*>(context)->append(static_cast<const char*>(data), static_cast<std::size_t>(size));
}

// ---- the catalog ----

std::string folder_name(const std::string& name) {
    std::string out;
    for (const char c : name) out += c == '/' || c == '\\' || static_cast<unsigned char>(c) < 32 ? '-' : c;
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    return out;
}

void read_catalog() {
    ready_com();
    Com<IShellItem> folder;
    Com<IEnumShellItems> items;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder.value))) ||
        FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items.value)))) {
        log("[host] Windows' list of programs cannot be read\n");
        return;
    }
    // Those under the desktop's own names already.
    std::set<std::string> taken = { "Settings", "Store", "Microsoft Store", "Task Manager", "Wallpapers", "Back to Windows",
                                    "Zandex desktop", browser_name() };
    if (!own_app("Files")) taken.insert({ "Files", "File Explorer" });
    if (!own_app("Notepad")) taken.insert("Notepad");
    if (!own_app("Terminal")) taken.insert(have_program(L"wt.exe") ? "Windows Terminal" : "Terminal");
    for (const std::string& name : gOwnNames) taken.insert("Zandex " + name);   // (the setup's shortcuts)
    int count = 0;
    for (;;) {
        Com<IShellItem> item;
        if (items->Next(1, &item.value, nullptr) != S_OK) break;
        PWSTR text = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &text))) continue;
        std::string name = narrow(text);
        CoTaskMemFree(text);
        if (FAILED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &text))) continue;
        const std::wstring id = text;
        CoTaskMemFree(text);
        if (name.empty() || name.find("ninstall") != std::string::npos || id.find(L"://") != std::wstring::npos) continue;
        if (id.find(L"immersivecontrolpanel") != std::wstring::npos || id.find(L"WindowsStore") != std::wstring::npos) continue;
        if (gOwnNames.count(name)) name += " (Windows)";
        if (!taken.insert(name).second) continue;
        while (name.size() > 60) {   // whole characters
            do name.pop_back(); while (!name.empty() && (static_cast<unsigned char>(name.back()) & 0xc0) == 0x80);
        }
        const std::string at = "/Apps/" + folder_name(name);
        Pixels pixels;
        const bool icon = shell_image(L"shell:AppsFolder\\" + id, 48, &pixels);
        if (icon) put_virtual(at + "/icon.png", encode_png(pixels));
        put_virtual(at + "/run", "");
        {
            std::lock_guard<std::mutex> guard(gLock);
            gLaunch[at + "/run"] = id;
        }
        put_virtual(at + "/app.json", "{ \"name\": " + quoted(name) + ", \"launch\": \"run\"" +
                                          (icon ? ", \"icon\": \"icon.png\"" : "") + " }\n");
        ++count;
    }
    log("[host] %d programs\n", count);
}

// ---- icons of files, read apart from the drawing ----

struct FileIcon {
    bool ready = false;
    Pixels pixels;
};
std::mutex gIconsLock;
std::condition_variable gIconsWanted;
std::map<std::string, FileIcon> gFileIcons;
std::deque<std::pair<std::string, int>> gIconQueue;

void icon_loop() {
    for (;;) {
        std::pair<std::string, int> job;
        {
            std::unique_lock<std::mutex> guard(gIconsLock);
            gIconsWanted.wait(guard, [] { return !gIconQueue.empty(); });
            job = gIconQueue.front();
            gIconQueue.pop_front();
        }
        Pixels pixels;
        const std::wstring path = real_path(job.first);
        if (!path.empty()) shell_image(path, job.second, &pixels);
        {
            std::lock_guard<std::mutex> guard(gIconsLock);
            gFileIcons[job.first] = { true, std::move(pixels) };
        }
        mark_changed();
    }
}

}  // namespace

bool own_app(const std::string& bundle) { return gOwn.count(bundle) != 0; }

bool shell_image(const std::wstring& shellPath, int size, Pixels* out) {
    ready_com();
    Com<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(shellPath.c_str(), nullptr, IID_PPV_ARGS(&factory.value)))) return false;
    HBITMAP bitmap = nullptr;
    if (FAILED(factory->GetImage({ size, size }, SIIGBF_ICONONLY, &bitmap))) return false;
    const bool ok = bitmap_pixels(bitmap, out);
    DeleteObject(bitmap);
    return ok;
}

bool icon_pixels(void* icon, int size, Pixels* out) {
    // Drawn on black and on white: what differs shines through.
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) {
        DeleteDC(dc);
        return false;
    }
    HGDIOBJ old = SelectObject(dc, bitmap);
    const std::size_t count = static_cast<std::size_t>(size) * size;
    const auto* pixels = static_cast<const std::uint32_t*>(bits);
    std::vector<std::uint32_t> on[2];
    bool ok = true;
    for (int pass = 0; pass < 2; ++pass) {
        RECT all = { 0, 0, size, size };
        FillRect(dc, &all, static_cast<HBRUSH>(GetStockObject(pass ? WHITE_BRUSH : BLACK_BRUSH)));
        ok = ok && DrawIconEx(dc, 0, 0, static_cast<HICON>(icon), size, size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        on[pass].assign(pixels, pixels + count);
    }
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    out->width = out->height = size;
    out->data.assign(count, 0);
    for (std::size_t i = 0; ok && i < count; ++i) {
        const int green = (on[0][i] >> 8) & 0xff, alpha = 255 - (static_cast<int>((on[1][i] >> 8) & 0xff) - green);
        if (alpha <= 0) continue;
        const std::uint32_t a = alpha > 255 ? 255 : static_cast<std::uint32_t>(alpha);
        const auto part = [&](int shift) {
            const std::uint32_t value = ((on[0][i] >> shift) & 0xff) * 255 / a;
            return (value > 255 ? 255 : value) << shift;
        };
        out->data[i] = (a << 24) | part(16) | part(8) | part(0);
    }
    return ok;
}

std::string encode_png(const Pixels& pixels) {
    std::vector<unsigned char> bytes(pixels.data.size() * 4);
    for (std::size_t i = 0; i < pixels.data.size(); ++i) {
        bytes[i * 4] = static_cast<unsigned char>(pixels.data[i] >> 16);
        bytes[i * 4 + 1] = static_cast<unsigned char>(pixels.data[i] >> 8);
        bytes[i * 4 + 2] = static_cast<unsigned char>(pixels.data[i]);
        bytes[i * 4 + 3] = static_cast<unsigned char>(pixels.data[i] >> 24);
    }
    std::string out;
    stbi_write_png_to_func(append_bytes, &out, pixels.width, pixels.height, 4, bytes.data(), pixels.width * 4);
    return out;
}

bool file_icon(const std::string& path, int size, Pixels* out) {
    std::lock_guard<std::mutex> guard(gIconsLock);
    const auto [at, fresh] = gFileIcons.try_emplace(path);
    if (fresh) {
        gIconQueue.emplace_back(path, size);
        gIconsWanted.notify_one();
    }
    if (!at->second.ready || at->second.pixels.width == 0) return false;
    *out = at->second.pixels;
    return true;
}

std::wstring browser_program() {
    static const std::wstring path = [] {
        const std::wstring found = association(ASSOCSTR_EXECUTABLE);
        return found.empty() ? std::wstring(L"msedge.exe") : found;
    }();
    return path;
}

const std::string& browser_name() {
    static const std::string name = [] {
        std::string found = narrow(association(ASSOCSTR_FRIENDLYAPPNAME));
        if (found.size() > 4 && found.compare(found.size() - 4, 4, ".exe") == 0) found.resize(found.size() - 4);
        return found.empty() || found.size() > 40 ? std::string("Browser") : found;
    }();
    return name;
}

void allow_foreground() {
    if (gOptions.snapshot) return;
    // Windows lets whoever had the last input choose the front window.
    INPUT key[2] = {};
    key[0].type = key[1].type = INPUT_KEYBOARD;
    key[0].ki.wVk = key[1].ki.wVk = 0xE8;   // (a key nothing uses)
    key[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, key, sizeof(INPUT));
    AllowSetForegroundWindow(ASFW_ANY);
}

void run_program(const std::vector<std::string>& arguments) {
    log("[host] run %s\n", arguments[0].c_str());
    std::thread([arguments] { run(arguments); }).detach();
}

void apps_start() {
    find_own_apps();
    add_bundle({ "Files", "Files", "folder", "Browse files and folders", "\"explorer\", \"folder\", \"disk\"", "Files" });
    add_bundle({ "Terminal", "Terminal", "terminal", "Type commands", "\"cmd\", \"powershell\", \"shell\", \"console\"", "Terminal" });
    add_bundle({ "Browser", browser_name(), "globe", "Browse the web", "\"browser\", \"web\", \"internet\"", browser_name() });
    add_bundle({ "Settings", "Settings", "settings", "Change how this PC works", "\"options\", \"control panel\"", "Settings" });
    add_bundle({ "Store", "Store", "package", "Get apps", "\"microsoft store\", \"install\"", "Store" });
    add_bundle({ "Notepad", "Notepad", "notepad", "Write text", "\"text\", \"edit\", \"notes\"", "Notepad" });
    add_bundle({ "TaskManager", "Task Manager", "activity", "See what is running", "\"cpu\", \"memory\", \"end task\"", "Task Manager" });
    add_bundle({ "Wallpapers", "Wallpapers", "image", "Choose a wallpaper", "\"background\", \"picture\"", "Wallpapers" });
    add_bundle({ "BackToWindows", "Back to Windows", "log-out", "Close the Zandex desktop and show Windows' own",
                 "\"quit\", \"exit\", \"close\", \"zandex\"", "Back to Windows" });
    wchar_t handler[8];
    DWORD size = 8;
    const HRESULT spotify = AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_EXECUTABLE, L"spotify", L"open", handler, &size);
    const bool music = SUCCEEDED(spotify) || spotify == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) || spotify == E_POINTER;
    if (music) add_bundle({ "Music", "Music", "music", "Spotify", "\"spotify\", \"songs\"", "Music" });
    std::string pins;
    const std::string key = "user." + account_name() + ".start.pins";
    if (!setting_get(key, &pins)) {
        setting_set(key, "Files,Terminal," + browser_name() + ",Store," + (music || own_app("Music") ? "Music," : "") +
                             "Settings,Photos,Calculator,Notepad,Task Manager,Wallpapers,Back to Windows");
    }
    if (gOptions.snapshot) std::thread(read_catalog).join();
    else std::thread(read_catalog).detach();
    std::thread(icon_loop).detach();
}

}  // namespace host
