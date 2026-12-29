// What the system's services tell the compositor: the settings store
// (settings-manager's protocol), the sound (audio-manager's, over Windows'
// output device), the network, the account and the clipboard.
#include "host.hpp"

#include <winsock2.h>
#include <windows.h>

#include <endpointvolume.h>
#include <iphlpapi.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <ws2tcpip.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include <instantos/accounts.h>
#include <instantos/audio.h>
#include <instantos/settings.h>

namespace host {

// ---- settings ----------------------------------------------------------------------

namespace {

std::mutex gSettingsLock;
std::map<std::string, std::string> gSettings;
is_region gRegion = {};

std::wstring settings_path() { return state_dir() + L"\\settings.conf"; }

std::string settings_text() {
    std::string text;
    for (const auto& [key, value] : gSettings) {
        const std::string line = key + "=" + value + "\n";
        if (text.size() + line.size() > sizeof(gRegion.text)) break;
        text += line;
    }
    return text;
}

void publish(bool keep) {
    const std::string text = settings_text();
    auto* sequence = reinterpret_cast<volatile LONG*>(&gRegion.seq);
    InterlockedIncrement(sequence);
    std::memcpy(gRegion.text, text.data(), text.size());
    gRegion.bytes = static_cast<std::uint32_t>(text.size());
    gRegion.count = static_cast<std::uint32_t>(gSettings.size());
    InterlockedIncrement(sequence);
    WakeByAddressAll(const_cast<LONG*>(sequence));
    if (!keep || gOptions.snapshot) return;
    // A new file, then over the old one: never half a file.
    const std::wstring next = settings_path() + L".new";
    HANDLE file = CreateFileW(next.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const bool whole = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
    CloseHandle(file);
    if (whole) MoveFileExW(next.c_str(), settings_path().c_str(), MOVEFILE_REPLACE_EXISTING);
}

void push(const std::string& key, const std::string& value, std::uint32_t most) {
    std::vector<std::string> list { value };
    for (std::uint32_t i = 0; i < 100; ++i) {
        const auto found = gSettings.find(key + "." + std::to_string(i));
        if (found == gSettings.end()) break;
        if (found->second != value && list.size() < most) list.push_back(found->second);
        gSettings.erase(found);
    }
    for (std::size_t i = 0; i < list.size(); ++i) gSettings[key + "." + std::to_string(i)] = list[i];
}

// What Windows decides here, whatever the desktop would like.
bool not_ours(const std::string& key) {
    const std::size_t dot = key.rfind("network.airplane");
    return dot != std::string::npos;
}

}  // namespace

void settings_start() {
    HANDLE file = CreateFileW(settings_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    std::string text;
    if (file != INVALID_HANDLE_VALUE) {
        text.resize(GetFileSize(file, nullptr));
        DWORD got = 0;
        if (!ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &got, nullptr)) got = 0;
        text.resize(got);
        CloseHandle(file);
    }
    std::lock_guard<std::mutex> guard(gSettingsLock);
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();   // (saved by Notepad)
        const std::size_t equals = line.find('=');
        if (equals != std::string::npos && equals > 0) gSettings[line.substr(0, equals)] = line.substr(equals + 1);
        at = end + 1;
    }
    gRegion.magic = IS_REGION_MAGIC;
    gRegion.version = IS_VERSION;
    gRegion.persistent = 1;
    gSettings["time.zone"] = "UTC";   // (the clock already is local: kernel.cpp)
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(name, &size)) gSettings["device.name"] = narrow(name);
    publish(false);
}

std::uint64_t settings_page() { return reinterpret_cast<std::uint64_t>(&gRegion); }

bool setting_get(const std::string& key, std::string* value) {
    std::lock_guard<std::mutex> guard(gSettingsLock);
    const auto found = gSettings.find(key);
    if (found == gSettings.end()) return false;
    *value = found->second;
    return true;
}

void setting_set(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> guard(gSettingsLock);
    std::string& now = gSettings[key];
    if (now == value) return;
    now = value;
    publish(true);
}

void settings_request(const void* data, void* answer) {
    is_request request;
    std::memcpy(&request, data, sizeof(request));
    request.key[IS_KEY_MAX - 1] = '\0';
    request.value[IS_VALUE_MAX - 1] = '\0';
    is_reply reply = {};
    const std::string key = request.key, value = request.value;
    std::lock_guard<std::mutex> guard(gSettingsLock);
    if (request.op == IS_OP_HELLO) {
        reply.handle = std::make_handle(std::HandleType::SharedMemory, 1);
    } else if (key.empty() || value.find('\n') != std::string::npos) {
        reply.status = IS_ERR_INVALID;
    } else if (not_ours(key)) {
        reply.status = IS_ERR_INVALID;
    } else {
        switch (request.op) {
        case IS_OP_SET: gSettings[key] = value; break;
        case IS_OP_DELETE: gSettings.erase(key); break;
        case IS_OP_DELETE_PREFIX:
            for (auto at = gSettings.lower_bound(key); at != gSettings.end() && at->first.compare(0, key.size(), key) == 0;) {
                at = gSettings.erase(at);
            }
            break;
        case IS_OP_PUSH: push(key, value, request.max ? request.max : 1); break;
        default: reply.status = IS_ERR_INVALID; break;
        }
        if (reply.status == IS_OK) publish(true);
    }
    std::memcpy(answer, &reply, sizeof(reply));
}

// Light or dark as Windows' own programs are: written the way Settings does
// at home (~/.config/theme.json, then theme.mode, which tells everyone).
namespace {
constexpr wchar_t kPersonalize[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

void read_windows_theme() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, kPersonalize, L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    const char* mode = light ? "light" : "dark";
    put_virtual(home_path() + "/.config/theme.json", std::string("{ \"mode\": \"") + mode + "\" }\n");
    setting_set("user." + account_name() + ".theme.mode", mode);
}
}  // namespace

void follow_windows_theme() {
    read_windows_theme();
    std::thread([] {
        HKEY key;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kPersonalize, 0, KEY_NOTIFY, &key) != ERROR_SUCCESS) return;
        while (RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, nullptr, FALSE) == ERROR_SUCCESS) {
            read_windows_theme();
            wake();
        }
        RegCloseKey(key);
    }).detach();
}

// ---- sound --------------------------------------------------------------------------

namespace {

template <class T> struct Com {
    T* value = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { if (value) value->Release(); }
    T* operator->() const { return value; }
    explicit operator bool() const { return value != nullptr; }
    void** out() { return reinterpret_cast<void**>(&value); }
};

void ready_com() {
    thread_local const HRESULT once = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)once;
}

bool default_output(Com<IMMDevice>& device) {
    ready_com();
    Com<IMMDeviceEnumerator> all;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), all.out()))) {
        return false;
    }
    return SUCCEEDED(all->GetDefaultAudioEndpoint(eRender, eMultimedia, &device.value));
}

std::string output_name(IMMDevice* device) {
    // PKEY_Device_FriendlyName
    static const PROPERTYKEY kName = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
    Com<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store.value))) return "Speakers";
    PROPVARIANT value;
    PropVariantInit(&value);
    std::string name = "Speakers";
    if (SUCCEEDED(store->GetValue(kName, &value)) && value.vt == VT_LPWSTR) name = narrow(value.pwszVal);
    PropVariantClear(&value);
    return name;
}

}  // namespace

void audio_request(const void* data, void* answer) {
    ia_request request;
    std::memcpy(&request, data, sizeof(request));
    ia_reply reply = {};
    reply.status = IA_ERR_NO_DEVICE;
    reply.device = IA_KEEP;
    reply.device_auto = 1;
    reply.device_rate = IA_DEVICE_RATE;
    Com<IMMDevice> device;
    Com<IAudioEndpointVolume> volume;
    if (default_output(device) &&
        SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, volume.out()))) {
        if (request.op == IA_OP_SET_MASTER && !gOptions.snapshot) {
            if (request.volume != IA_KEEP) {
                volume->SetMasterVolumeLevelScalar(static_cast<float>(request.volume > 100 ? 100 : request.volume) / 100.0f, nullptr);
            }
            if (request.mute != IA_KEEP) volume->SetMute(request.mute != 0, nullptr);
        }
        float level = 0;
        BOOL muted = FALSE;
        volume->GetMasterVolumeLevelScalar(&level);
        volume->GetMute(&muted);
        reply.status = IA_OK;
        reply.has_device = 1;
        reply.device = 0;
        reply.master_volume = static_cast<std::uint32_t>(level * 100.0f + 0.5f);
        reply.master_mute = muted ? 1 : 0;
    }
    std::memcpy(answer, &reply, sizeof(reply));
}

std::uint64_t audio_call(std::uint64_t command, std::uint64_t index, std::uint64_t out) {
    if (command != static_cast<std::uint64_t>(std::AudioCommand::Info) || index != 0) return error(19);
    Com<IMMDevice> device;
    if (!default_output(device)) return error(19);
    auto* info = pointer<std::AudioDeviceInfo>(out);
    *info = {};
    const std::string name = output_name(device.value);
    std::strncpy(info->name, "wasapi", sizeof(info->name) - 1);
    std::strncpy(info->label, name.c_str(), sizeof(info->label) - 1);
    info->rate = 48000;
    info->channels = 2;
    info->bits = 16;
    info->present = 1;
    return 0;
}

// ---- network ------------------------------------------------------------------------

namespace {

std::NetConfig read_network() {
    std::NetConfig config = {};
    DWORD index = 0;
    // The adapter the internet is reached through (nothing is sent).
    if (GetBestInterface(htonl(0x08080808), &index) != NO_ERROR) index = 0;
    std::vector<unsigned char> buffer(32 * 1024);
    ULONG size = static_cast<ULONG>(buffer.size());
    auto* first = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    ULONG result = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                        nullptr, first, &size);
    if (result == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        first = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        result = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                      nullptr, first, &size);
    }
    if (result != NO_ERROR) return config;
    for (const auto* adapter = first; adapter; adapter = adapter->Next) {
        if (index == 0 || adapter->IfIndex != index || adapter->OperStatus != IfOperStatusUp) continue;
        config.linkUp = 1;
        if (adapter->FirstUnicastAddress) {
            const auto* address = reinterpret_cast<const sockaddr_in*>(adapter->FirstUnicastAddress->Address.lpSockaddr);
            config.address = address->sin_addr.s_addr;
            config.flags = std::NetConfigUp;
        }
        std::strncpy(config.device, adapter->IfType == IF_TYPE_IEEE80211 ? "wlan" : "ethernet", sizeof(config.device) - 1);
    }
    return config;
}

}  // namespace

std::uint64_t net_config(std::NetConfig* out, std::uint64_t lastGeneration) {
    static std::mutex lock;
    static std::NetConfig last = {};
    static std::uint64_t generation = 0;
    for (;;) {
        {
            const std::NetConfig now = read_network();
            std::lock_guard<std::mutex> guard(lock);
            if (generation == 0 || now.flags != last.flags || now.linkUp != last.linkUp || now.address != last.address) {
                last = now;
                ++generation;
            }
            if (generation != lastGeneration) {
                *out = last;
                out->generation = generation;
                return 0;
            }
        }
        // Until an address comes or goes.
        OVERLAPPED wait = {};
        wait.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE handle = nullptr;
        if (NotifyAddrChange(&handle, &wait) == ERROR_IO_PENDING) {
            if (WaitForSingleObject(wait.hEvent, 10000) != WAIT_OBJECT_0) {
                CancelIPChangeNotify(&wait);
                WaitForSingleObject(wait.hEvent, INFINITE);   // (the kernel is done with `wait`)
            }
        } else {
            ::Sleep(5000);
        }
        CloseHandle(wait.hEvent);
    }
}

// ---- accounts -----------------------------------------------------------------------

std::uint64_t accounts_call(std::uint64_t op, std::uint64_t a, std::uint64_t b) {
    if (op == AC__LIST) {
        if (b < 1) return 0;
        auto* account = pointer<ac_account>(a);
        *account = {};
        account->uid = account->gid = 1000;
        account->flags = AC_ADMIN | AC_NO_PASSWORD | AC_AUTO_LOGIN;
        std::strncpy(account->name, account_name().c_str(), sizeof(account->name) - 1);
        std::strncpy(account->display_name, account_display_name().c_str(), sizeof(account->display_name) - 1);
        std::strncpy(account->home, home_path().c_str(), sizeof(account->home) - 1);
        return 1;
    }
    if (op == AC__STATUS) {
        auto* status = pointer<ac_status_info>(a);
        *status = {};
        status->flags = AC_PERSISTENT;
        status->count = 1;
        std::strncpy(status->forced_auto_login, account_name().c_str(), sizeof(status->forced_auto_login) - 1);
        return 0;
    }
    return error(1);
}

// ---- clipboard ----------------------------------------------------------------------

// Setting a text ("Copy path"); Windows keeps the clipboard and its history
// (Win+V) itself.
std::uint64_t clipboard_call(std::uint64_t op, std::uint64_t a, std::uint64_t b, std::uint64_t, std::uint64_t) {
    if (op == std::ClipboardSequence) return GetClipboardSequenceNumber();
    if (op == std::ClipboardList) return 0;
    if (op != std::ClipboardSet || gOptions.snapshot) return error(2);
    const auto* formats = pointer<const std::ClipboardFormatIn>(a);
    for (std::uint64_t i = 0; i < b; ++i) {
        if (std::strcmp(pointer<const char>(formats[i].mime), "text/plain") != 0) continue;
        const std::wstring text = wide(std::string(pointer<const char>(formats[i].data), formats[i].size));
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
        if (!memory) return error(12);
        std::memcpy(GlobalLock(memory), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(memory);
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (OpenClipboard(nullptr)) {
                EmptyClipboard();
                const bool set = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
                CloseClipboard();
                if (!set) GlobalFree(memory);
                return set ? GetClipboardSequenceNumber() : error(5);
            }
            ::Sleep(10);
        }
        GlobalFree(memory);
        return error(16);
    }
    return error(22);
}

}  // namespace host
