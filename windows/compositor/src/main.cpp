// ZandexDesktop.exe: starts the compositor on its Windows side.
//   ZandexDesktop.exe                      the desktop, until "Back to Windows"
//   ... --snapshot OUT.png [--press X,Y[,right]] [--type TEXT]
//                                          one picture of it, nothing on the screen
//   ... --sign-in                          as Windows starts it: nothing when it runs already
//   ... --quit                             ends the one that runs, and waits for it (the setup)
//   ... --keep-taskbar                     Windows' own taskbar stays (tests)
//   ... --restore-when PID                 its own watchdog (overlay.cpp)
#include "host.hpp"

#include <windows.h>

#include <knownfolders.h>
#define SECURITY_WIN32
#include <security.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdlib>
#include <cwchar>
#include <thread>

int zandex_compositor_main(int argc, char** argv);

namespace host {

Options gOptions;

namespace {
// "ZandexDesktop"; a test's own name keeps it clear of the one in use.
const std::wstring& instance_name() {
    static const std::wstring name = [] {
        wchar_t text[64] = {};
        const DWORD size = GetEnvironmentVariableW(L"ZANDEX_DESKTOP_NAME", text, 64);
        return std::wstring(size > 0 && size < 64 ? text : L"ZandexDesktop");
    }();
    return name;
}
std::atomic<bool> gEnding { false };

struct Step {
    int x = 0, y = 0;
    bool right = false;
    std::string text;   // typed, when not a press
};
std::vector<Step> gSteps;

[[noreturn]] void end(int code) {
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));   // (other threads are still drawing)
    for (;;) ::Sleep(1000);
}

bool write_file(const std::wstring& path, const std::string& bytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    return ok;
}

void take_snapshot() {
    ::Sleep(3000);
    for (const Step& step : gSteps) {
        if (step.text.empty()) press(step.x, step.y, step.right);
        else type_text(step.text);
        ::Sleep(1200);
    }
    const Size size = screen_size();
    Pixels picture;
    picture.width = size.width;
    picture.height = size.height;
    picture.data.resize(static_cast<std::size_t>(size.width) * size.height);
    lock_pixels();
    for (std::size_t i = 0; i < picture.data.size(); ++i) {
        picture.data[i] = desktop_pixels()[i];
    }
    frames_into(picture);
    for (std::size_t i = 0; i < picture.data.size(); ++i) picture.data[i] = blend_over(picture.data[i], overlay_pixels()[i]);
    unlock_pixels();
    end(write_file(gOptions.snapshotPath, encode_png(picture)) ? 0 : 1);
}

std::string read_account_name() {
    wchar_t text[256] = {};
    DWORD size = 256;
    std::string out;
    if (GetUserNameW(text, &size)) {
        for (const char c : narrow(text)) {
            const char lower = c >= 'A' && c <= 'Z' ? static_cast<char>(c | 32) : c;
            if ((lower >= 'a' && lower <= 'z') || (!out.empty() && lower >= '0' && lower <= '9')) out += lower;
        }
    }
    if (out.size() > 24) out.resize(24);
    return out.empty() || out == "root" ? "user" : out;
}

}  // namespace

const std::wstring& state_dir() {
    static const std::wstring path = [] {
        PWSTR local = nullptr;
        std::wstring out;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local))) out = local;
        CoTaskMemFree(local);
        out += L"\\" + instance_name();
        CreateDirectoryW(out.c_str(), nullptr);
        CreateDirectoryW((out + L"\\config").c_str(), nullptr);
        CreateDirectoryW((out + L"\\local").c_str(), nullptr);
        return out;
    }();
    return path;
}

namespace {
std::wstring beside(const wchar_t* name) {
    static const std::wstring folder = [] {
        wchar_t self[1024];
        GetModuleFileNameW(nullptr, self, 1024);
        const std::wstring whole = self;
        return whole.substr(0, whole.find_last_of(L'\\') + 1);
    }();
    return folder + name;
}
}  // namespace

const std::wstring& assets_dir() {
    static const std::wstring path = GetFileAttributesW(beside(L"data\\Assets").c_str()) != INVALID_FILE_ATTRIBUTES
                                         ? beside(L"data\\Assets") : beside(L"System\\Assets");
    return path;
}

const std::wstring& programs_dir() {
    static const std::wstring path = [] {
        for (const wchar_t* place : { L"", L"..\\apps\\windows\\" }) {   // (the second in a build/ folder)
            wchar_t whole[1024] = {};
            if (GetFileAttributesW(beside((std::wstring(place) + L"Apps").c_str()).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            if (GetFullPathNameW(beside(place).c_str(), 1024, whole, nullptr)) return std::wstring(whole);
        }
        return std::wstring();
    }();
    return path;
}

const std::string& account_name() {
    static const std::string name = read_account_name();
    return name;
}

const std::string& account_display_name() {
    static const std::string name = [] {
        wchar_t text[256] = {};
        ULONG size = 256;
        if (GetUserNameExW(NameDisplay, text, &size) && text[0]) return narrow(text);
        DWORD length = 256;
        return GetUserNameW(text, &length) ? narrow(text) : account_name();
    }();
    return name;
}

void quit() {
    if (gEnding.exchange(true)) return;
    if (!gOptions.snapshot) shell_give_back();
    end(0);
}

void restart() {
    if (gEnding.exchange(true)) return;
    shell_give_back();
    wchar_t self[1024];
    GetModuleFileNameW(nullptr, self, 1024);
    std::wstring command = L"\"" + std::wstring(self) + L"\" --again";
    STARTUPINFOW start = {};
    start.cb = sizeof(start);
    PROCESS_INFORMATION process = {};
    CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &start, &process);
    end(0);
}

}  // namespace host

void hosted_lock() { LockWorkStation(); }
void hosted_sign_out() { ExitWindowsEx(EWX_LOGOFF, SHTDN_REASON_FLAG_PLANNED); }

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    using namespace host;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int count = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    bool again = false, signIn = false, ends = false;
    for (int i = 1; i < count; ++i) {
        const std::wstring option = arguments[i];
        const wchar_t* value = i + 1 < count ? arguments[i + 1] : nullptr;
        if (option == L"--again") again = true;
        else if (option == L"--sign-in") signIn = true;
        else if (option == L"--quit") ends = true;
        else if (option == L"--keep-taskbar") gOptions.keepTaskbar = true;
        else if (option == L"--restore-when" && value) return shell_restore_when(wcstoul(value, nullptr, 10)) ? 1 : 0;
        else if (option == L"--snapshot" && value) {
            gOptions.snapshot = true;
            gOptions.snapshotPath = value;
            ++i;
        } else if (option == L"--press" && value) {
            Step step;
            wchar_t* rest = nullptr;
            step.x = static_cast<int>(wcstol(value, &rest, 10));
            if (*rest == L',') step.y = static_cast<int>(wcstol(rest + 1, &rest, 10));
            step.right = *rest == L',';
            gSteps.push_back(step);
            ++i;
        } else if (option == L"--type" && value) {
            Step step;
            step.text = narrow(value);
            if (!step.text.empty()) gSteps.push_back(step);
            ++i;
        }
    }

    if (!gOptions.snapshot) {
        HANDLE running = CreateMutexW(nullptr, FALSE, (L"Local\\" + instance_name() + L".Running").c_str());
        const DWORD got = WaitForSingleObject(running, again ? 15000 : 0);
        HANDLE ending = CreateEventW(nullptr, FALSE, FALSE, (L"Local\\" + instance_name() + L".Quit").c_str());
        if (ends) {
            if (got == WAIT_OBJECT_0 || got == WAIT_ABANDONED) return 0;
            SetEvent(ending);
            return WaitForSingleObject(running, 10000) == WAIT_TIMEOUT ? 1 : 0;
        }
        if (got != WAIT_OBJECT_0 && got != WAIT_ABANDONED) {
            if (signIn) return 0;
            if (MessageBoxW(nullptr, L"The Zandex desktop is running. Go back to the Windows desktop?", L"Zandex",
                            MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) == IDYES) {
                SetEvent(ending);
            }
            return 0;
        }
        std::thread([ending] {
            WaitForSingleObject(ending, INFINITE);
            quit();
        }).detach();
    }

    // The compositor's C library sees HOME; the programs we start must not.
    wchar_t before[1024];
    const DWORD had = GetEnvironmentVariableW(L"HOME", before, 1024);
    _putenv_s("HOME", home_path().c_str());
    SetEnvironmentVariableW(L"HOME", had && had < 1024 ? before : nullptr);

    put_virtual("/etc/mtab", "/dev/root / ext4 rw 0 0\n");
    settings_start();
    follow_windows_theme();
    apps_start();
    windows_start();
    frames_start();
    if (!gOptions.snapshot) watch_desktop_folder();
    if (gOptions.snapshot) std::thread(take_snapshot).detach();
    char program[] = "graphics-compositor", greeter[] = "--greeter";
    char* argv[] = { program, greeter, nullptr };
    zandex_compositor_main(2, argv);
    if (!gOptions.snapshot) {
        shell_give_back();
        MessageBoxW(nullptr, L"The Zandex desktop could not start. %LOCALAPPDATA%\\ZandexDesktop\\log.txt says why.", L"Zandex",
                    MB_ICONERROR | MB_TOPMOST);
    }
    end(1);
}
