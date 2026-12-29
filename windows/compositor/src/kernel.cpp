// The system calls the compositor makes, answered by Windows: what the
// Zandex kernel does for it at home. Numbers and structs are syscall.hpp's.
#include "host.hpp"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>

#include <instantos/audio.h>
#include <instantos/settings.h>

namespace host {

namespace {

// ---- the log ----
std::mutex gLogLock;
HANDLE gLog = INVALID_HANDLE_VALUE;

void write_log(const char* text, std::size_t length) {
    std::lock_guard<std::mutex> guard(gLogLock);
    if (gLog == INVALID_HANDLE_VALUE) {
        const std::wstring path = state_dir() + (gOptions.snapshot ? L"\\snapshot.log" : L"\\log.txt");
        gLog = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (gLog == INVALID_HANDLE_VALUE) return;
    }
    DWORD written = 0;
    WriteFile(gLog, text, static_cast<DWORD>(length), &written, nullptr);
}

// ---- queues ----
struct Queue {
    std::mutex lock;
    std::condition_variable changed;
    std::deque<std::IPCMessage> messages;
};
std::mutex gQueuesLock;
std::vector<std::unique_ptr<Queue>> gQueues;
std::atomic<Queue*> gCompositor { nullptr };

enum ServiceSlot : std::uint64_t { kSettingsService = 1, kAudioService = 2 };

Queue* queue_of(std::uint64_t handle) {
    if ((handle >> std::HANDLE_TYPE_SHIFT) != static_cast<std::uint64_t>(std::HandleType::EventQueue)) return nullptr;
    std::lock_guard<std::mutex> guard(gQueuesLock);
    const std::uint64_t slot = handle & std::HANDLE_SLOT_MASK;
    return slot < gQueues.size() ? gQueues[slot].get() : nullptr;
}

void send(Queue* queue, const std::IPCMessage& message) {
    {
        std::lock_guard<std::mutex> guard(queue->lock);
        const bool empty = message.flags == 0;
        // One waiting wake-up is as good as many.
        if (empty && !queue->messages.empty()) return;
        if (queue->messages.size() > 4096) return;
        queue->messages.push_back(message);
    }
    queue->changed.notify_one();
}

std::uint64_t receive(Queue* queue, std::IPCMessage* out, bool wait) {
    std::unique_lock<std::mutex> guard(queue->lock);
    while (queue->messages.empty()) {
        if (!wait) return kFailed;
        queue->changed.wait(guard);
    }
    *out = queue->messages.front();
    queue->messages.pop_front();
    return 0;
}

// ---- time ----
std::uint64_t uptime_ns() {
    static const std::int64_t frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart / frequency) * 1000000000ull +
           static_cast<std::uint64_t>(now.QuadPart % frequency) * 1000000000ull / static_cast<std::uint64_t>(frequency);
}

constexpr std::uint64_t kUnixEpoch = 116444736000000000ull;   // 1970 as a FILETIME

// The compositor's clock is local time under the name UTC (time.zone is set
// to UTC): Windows knows every zone and its rules, the compositor's table
// only some.
std::uint64_t local_unix_ns() {
    FILETIME utc, local;
    GetSystemTimePreciseAsFileTime(&utc);
    SYSTEMTIME a, b;
    FileTimeToSystemTime(&utc, &a);
    SystemTimeToTzSpecificLocalTime(nullptr, &a, &b);
    b.wMilliseconds = a.wMilliseconds;
    SystemTimeToFileTime(&b, &local);
    const std::uint64_t value = (static_cast<std::uint64_t>(local.dwHighDateTime) << 32) | local.dwLowDateTime;
    return (value - kUnixEpoch) * 100;
}

std::uint64_t futex_wait(std::uint64_t address, std::uint32_t expected, std::uint64_t timeoutNs) {
    auto* word = pointer<volatile std::uint32_t>(address);
    if (*word != expected) return error(11);
    const DWORD ms = timeoutNs == ~0ull ? INFINITE : static_cast<DWORD>((timeoutNs + 999999) / 1000000);
    if (!WaitOnAddress(word, &expected, 4, ms) && GetLastError() == ERROR_TIMEOUT) return error(110);
    return 0;
}

std::uint64_t spawn(std::uint64_t path, std::uint64_t argv) {
    std::vector<std::string> arguments;
    const char* const* given = pointer<const char* const>(argv);
    for (int i = 0; given && given[i]; ++i) arguments.emplace_back(given[i]);
    if (arguments.empty()) arguments.emplace_back(pointer<const char>(path));
    if (arguments[0] == "/bin/runas" && arguments.size() >= 3) arguments.erase(arguments.begin(), arguments.begin() + 2);
    if (gOptions.snapshot) {
        log("[host] would start %s\n", arguments[0].c_str());
        return 100;
    }
    run_program(arguments);
    return 100;
}

std::uint64_t reboot(std::uint64_t mode) {
    if (gOptions.snapshot) return error(1);
    HANDLE token;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        TOKEN_PRIVILEGES privileges = {};
        privileges.PrivilegeCount = 1;
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege", &privileges.Privileges[0].Luid);
        AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
        CloseHandle(token);
    }
    const bool restarts = mode == static_cast<std::uint64_t>(std::RebootMode::Restart);
    // Programs with unsaved work may still say no: nothing is forced.
    ExitWindowsEx(restarts ? EWX_REBOOT : EWX_POWEROFF, SHTDN_REASON_FLAG_PLANNED);
    return 0;
}

std::uint64_t request(std::uint64_t handle, const std::IPCMessage* message, void* reply, std::uint64_t capacity,
                      std::uint64_t* size) {
    if ((handle >> std::HANDLE_TYPE_SHIFT) != static_cast<std::uint64_t>(std::HandleType::Service)) return kFailed;
    const std::uint64_t slot = handle & std::HANDLE_SLOT_MASK;
    if (slot == kSettingsService && capacity >= sizeof(is_reply)) {
        settings_request(message->data, reply);
        if (size) *size = sizeof(is_reply);
        return 0;
    }
    if (slot == kAudioService && capacity >= sizeof(ia_reply)) {
        audio_request(message->data, reply);
        if (size) *size = sizeof(ia_reply);
        return 0;
    }
    return kFailed;
}

}  // namespace

void log(const char* format, ...) {
    char line[1024];
    va_list arguments;
    va_start(arguments, format);
    const int length = vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (length > 0) write_log(line, static_cast<std::size_t>(length) < sizeof(line) ? length : sizeof(line) - 1);
}

void post_message(const std::IPCMessage& message) {
    if (Queue* queue = gCompositor.load()) send(queue, message);
}
void post(const std::Event& event) { post_message(std::make_event_message(event)); }
void wake() { post_message({}); }

std::int64_t unix_now_local() { return static_cast<std::int64_t>(local_unix_ns() / 1000000000ull); }

std::uint64_t shift_file_time(std::uint64_t fileTime) {
    if (fileTime < kUnixEpoch) return 0;
    FILETIME utc = { static_cast<DWORD>(fileTime), static_cast<DWORD>(fileTime >> 32) };
    SYSTEMTIME a, b;
    FILETIME local;
    if (!FileTimeToSystemTime(&utc, &a) || !SystemTimeToTzSpecificLocalTime(nullptr, &a, &b) ||
        !SystemTimeToFileTime(&b, &local)) {
        return (fileTime - kUnixEpoch) / 10000000ull;
    }
    return (((static_cast<std::uint64_t>(local.dwHighDateTime) << 32) | local.dwLowDateTime) - kUnixEpoch) / 10000000ull;
}

}  // namespace host

extern "C" std::uint64_t _syscall_impl(std::uint64_t number, std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d,
                                       std::uint64_t e) {
    using namespace host;
    using S = std::Syscall;
    const S call = static_cast<S>(number);
    bool handled = false;
    const std::uint64_t file = file_call(call, a, b, c, &handled);
    if (handled) return file;
    switch (call) {
    case S::Exit:
        log("[host] the compositor ended (%llu)\n", static_cast<unsigned long long>(a));
        quit();
        return 0;
    case S::GetPID: return GetCurrentThreadId();
    case S::GetTgid: return GetCurrentProcessId();
    case S::GetUID: return 1000;
    case S::GetGID: return 1000;
    case S::Yield: SwitchToThread(); return 0;
    case S::Sleep: ::Sleep(static_cast<DWORD>(a)); return 0;
    case S::SleepNs: ::Sleep(static_cast<DWORD>((a + 999999) / 1000000)); return 0;
    case S::GetTime: return uptime_ns() / 1000000;
    case S::GetTimeNs: return uptime_ns();
    case S::GetUnixTime: return local_unix_ns() / 1000000000ull;
    case S::GetUnixTimeNs: return local_unix_ns();
    case S::SerialWrite: log("%.*s", static_cast<int>(b), pointer<const char>(a)); return b;

    // The screen as one buffer of memory: the layers are what is shown.
    case S::FBInfo: {
        const Size size = screen_size();
        auto* info = pointer<std::FBInfo>(a);
        *info = {};
        info->width = static_cast<std::uint32_t>(size.width);
        info->height = static_cast<std::uint32_t>(size.height);
        info->pitch = info->width;
        info->fbSize = static_cast<std::uint64_t>(size.width) * size.height * 4;
        info->redMask = 0xff0000;
        info->greenMask = 0xff00;
        info->blueMask = 0xff;
        return 0;
    }
    case S::FBMap: {
        static std::vector<std::uint32_t> pixels;
        const Size size = screen_size();
        pixels.assign(static_cast<std::size_t>(size.width) * size.height, 0);
        return reinterpret_cast<std::uint64_t>(pixels.data());
    }
    case S::FBFlush: return 0;

    case S::QueueCreate: {
        std::lock_guard<std::mutex> guard(gQueuesLock);
        gQueues.push_back(std::make_unique<Queue>());
        return std::make_handle(std::HandleType::EventQueue, gQueues.size() - 1);
    }
    case S::QueueSend: {
        Queue* queue = queue_of(a);
        if (!queue) return kFailed;
        send(queue, *pointer<const std::IPCMessage>(b));
        return 0;
    }
    case S::QueueReceive: {
        Queue* queue = queue_of(a);
        return queue ? receive(queue, pointer<std::IPCMessage>(b), c != 0) : kFailed;
    }
    case S::QueueReply: return 0;   // (nobody of ours waits for an answer)
    case S::QueueRequest: return request(a, pointer<const std::IPCMessage>(b), pointer<void>(c), d, pointer<std::uint64_t>(e));
    case S::ServiceRegister:
        gCompositor = queue_of(b);
        return gCompositor ? 0 : kFailed;
    case S::ServiceConnect: {
        const std::string name = pointer<const char>(a);
        if (name == IS_SERVICE) return std::make_handle(std::HandleType::Service, kSettingsService);
        if (name == IA_SERVICE) return std::make_handle(std::HandleType::Service, kAudioService);
        return kFailed;
    }
    case S::SharedMap:
        return a == std::make_handle(std::HandleType::SharedMemory, 1) ? settings_page() : kFailed;
    case S::FutexWait: return futex_wait(a, static_cast<std::uint32_t>(b), c);
    case S::FutexWake: WakeByAddressAll(pointer<void>(a)); return 1;

    case S::WindowList: return window_list(pointer<std::WindowInfo>(a), b);
    case S::WindowFocus:
        if (!gOptions.snapshot) window_focus(a);
        return 0;
    case S::WindowControl: {
        const auto action = static_cast<std::WindowControlAction>(b);
        if (gOptions.snapshot) return 0;
        if (action == std::WindowControlAction::GrabKeyboard) grab_keyboard(true);
        else if (action == std::WindowControlAction::ReleaseKeyboard) grab_keyboard(false);
        else window_control(a, action);
        return 0;
    }
    case S::Spawn: return spawn(a, b);
    case S::Clipboard: return clipboard_call(a, b, c, d, e);
    case S::Accounts: return accounts_call(a, b, c);
    case S::NetGetConfig: return net_config(pointer<std::NetConfig>(a), b);
    case S::Audio: return audio_call(a, b, c);
    case S::SysStats:
        if (a == std::SysStatsProcesses && d) *pointer<std::uint64_t>(d) = 0;
        return 0;   // no processes named: every window is the account's
    case S::Reboot: return reboot(a);
    // Windows are moved and sized by Windows; the rest has no use here.
    default: return kFailed;
    }
}
