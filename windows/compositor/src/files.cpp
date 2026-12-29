// The files the compositor sees. A few folders are Windows' own, the rest is
// made up in memory:
//   /System/Assets   data\Assets or System\Assets beside the program (icons, fonts ...)
//   /Users/<name>    the user's folder, with Desktop, Documents ... where
//                    Windows keeps them; .config and .local are ours
//   /XTDrives/C      C:\
//   /Apps/<Name>     the programs: Zandex's own from Apps\ beside this one,
//                    Windows' made up (apps.cpp)
// Nothing of the user's is ever overwritten or deleted from here: a file is
// only made new, moved, or sent to the Recycle Bin.
#include "host.hpp"

#include <windows.h>

#include <fcntl.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace host {

namespace {

std::mutex gLock;
std::map<std::string, Bytes> gVirtual;

struct OpenFile {
    HANDLE file = INVALID_HANDLE_VALUE;
    Bytes bytes;
    std::uint64_t offset = 0;
};
std::map<std::uint64_t, OpenFile> gOpen;
std::uint64_t gNextSlot = 16;

bool starts(const std::string& text, const std::string& prefix) { return text.compare(0, prefix.size(), prefix) == 0; }
// `path` is `root` or lies in it; `rest` is what follows ("" or "/...").
bool under(const std::string& path, const std::string& root, std::string* rest) {
    if (!starts(path, root) || (path.size() > root.size() && path[root.size()] != '/')) return false;
    *rest = path.substr(root.size());
    return true;
}

std::wstring known_folder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &path))) out = path;
    CoTaskMemFree(path);
    return out;
}

struct Folder {
    const char* name;
    std::wstring path;
};
const std::vector<Folder>& user_folders() {
    static const std::vector<Folder> folders = {
        { "/Desktop", known_folder(FOLDERID_Desktop) },     { "/Documents", known_folder(FOLDERID_Documents) },
        { "/Downloads", known_folder(FOLDERID_Downloads) }, { "/Pictures", known_folder(FOLDERID_Pictures) },
        { "/Music", known_folder(FOLDERID_Music) },         { "/Videos", known_folder(FOLDERID_Videos) },
    };
    return folders;
}
const std::wstring& public_desktop() {
    static const std::wstring path = known_folder(FOLDERID_PublicDesktop);
    return path;
}

std::wstring slashes(const std::string& rest) {
    std::wstring out = wide(rest);
    std::replace(out.begin(), out.end(), L'/', L'\\');
    return out;
}

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// The names people do not see: "Chrome.lnk" is "Chrome".
bool hidden_ending(const std::wstring& name, std::size_t* length) {
    for (const wchar_t* ending : { L".lnk", L".url" }) {
        if (name.size() > 4 && same_text(name.substr(name.size() - 4), ending)) {
            *length = name.size() - 4;
            return true;
        }
    }
    return false;
}

// A name on the desktop: the user's desktop or everyone's, ending or not.
std::wstring desktop_file(const std::string& rest) {
    const std::wstring name = slashes(rest);
    const std::wstring& own = user_folders()[0].path;
    if (rest.empty()) return own;
    for (const std::wstring* root : { &own, &public_desktop() }) {
        if (root->empty()) continue;
        for (const wchar_t* ending : { L"", L".lnk", L".url" }) {
            if (exists(*root + name + ending)) return *root + name + ending;
        }
    }
    return own + name;
}

std::string clean(const char* path) {
    std::string out = path ? path : "";
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    if (out.find("/../") != std::string::npos || (out.size() >= 3 && out.compare(out.size() - 3, 3, "/..") == 0)) return "";
    return out;
}

Bytes find_virtual(const std::string& path) {
    std::lock_guard<std::mutex> guard(gLock);
    const auto found = gVirtual.find(path);
    return found == gVirtual.end() ? nullptr : found->second;
}
bool is_virtual_folder(const std::string& path) {
    if (path == "/" || path == "/Apps" || path == "/Users" || path == "/XTDrives") return true;
    std::lock_guard<std::mutex> guard(gLock);
    const auto next = gVirtual.lower_bound(path + "/");
    return next != gVirtual.end() && starts(next->first, path + "/");
}

constexpr std::uint32_t kFileMode = 0100644, kFolderMode = 0040755;

void fill(std::Stat* out, bool folder, std::uint64_t size, std::uint64_t changed) {
    *out = {};
    out->st_mode = folder ? kFolderMode : kFileMode;
    out->st_nlink = 1;
    out->st_uid = out->st_gid = 1000;
    out->st_size = size;
    out->st_blksize = 4096;
    out->st_blocks = (size + 511) / 512;
    out->st_atime = out->st_mtime = out->st_ctime = changed;
}

std::uint64_t stat_path(const std::string& path, std::Stat* out) {
    if (const Bytes bytes = find_virtual(path)) {
        fill(out, false, bytes->size(), 0);
        return 0;
    }
    const std::wstring real = real_path(path);
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!real.empty() && GetFileAttributesExW(real.c_str(), GetFileExInfoStandard, &data)) {
        const std::uint64_t changed = (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                                      data.ftLastWriteTime.dwLowDateTime;
        fill(out, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
             (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow, shift_file_time(changed));
        return 0;
    }
    if (is_virtual_folder(path)) {
        fill(out, true, 0, 0);
        return 0;
    }
    return error(2);
}

std::uint64_t add_open(OpenFile file) {
    std::lock_guard<std::mutex> guard(gLock);
    const std::uint64_t handle = std::make_handle(std::HandleType::File, gNextSlot++);
    gOpen[handle] = std::move(file);
    return handle;
}

std::uint64_t open_path(const std::string& path, std::uint64_t flags) {
    const bool writes = (flags & (O_WRONLY | O_RDWR)) != 0;
    if (const Bytes bytes = find_virtual(path)) {
        if (writes) return error(13);
        OpenFile file;
        file.bytes = bytes;
        return add_open(std::move(file));
    }
    const std::wstring real = real_path(path);
    if (real.empty()) return error(2);
    DWORD how = OPEN_EXISTING;
    if (writes) {
        // Our own files may be written over; the user's are only made new.
        const bool ours = starts(narrow(real), narrow(state_dir()) + "\\");
        if (!ours && exists(real)) return error(17);
        how = !(flags & O_CREAT) ? OPEN_EXISTING : ours ? CREATE_ALWAYS : CREATE_NEW;
    }
    OpenFile file;
    file.file = CreateFileW(real.c_str(), writes ? GENERIC_WRITE : GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, how, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file.file == INVALID_HANDLE_VALUE) return error(2);
    return add_open(std::move(file));
}

bool take(std::uint64_t handle, OpenFile* out) {
    std::lock_guard<std::mutex> guard(gLock);
    const auto found = gOpen.find(handle);
    if (found == gOpen.end()) return false;
    *out = found->second;
    return true;
}

std::uint64_t read_file(std::uint64_t handle, void* buffer, std::uint64_t count) {
    OpenFile file;
    if (!take(handle, &file)) return error(9);
    if (!file.bytes) {
        DWORD got = 0;
        const DWORD want = count > 0x40000000 ? 0x40000000 : static_cast<DWORD>(count);
        return ReadFile(file.file, buffer, want, &got, nullptr) ? got : error(5);
    }
    const std::uint64_t left = file.offset < file.bytes->size() ? file.bytes->size() - file.offset : 0;
    const std::uint64_t got = count < left ? count : left;
    std::copy_n(file.bytes->data() + file.offset, got, static_cast<char*>(buffer));
    std::lock_guard<std::mutex> guard(gLock);
    gOpen[handle].offset += got;
    return got;
}

std::uint64_t map_file(const std::uint64_t* args) {
    OpenFile file;
    if (!take(args[4], &file) || file.bytes || args[5] != 0) return error(22);
    HANDLE mapping = CreateFileMappingW(file.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) return error(12);
    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(args[1]));
    CloseHandle(mapping);
    return view ? reinterpret_cast<std::uint64_t>(view) : error(12);
}

std::uint64_t list_folder(const std::string& path, std::DirEntry* out, std::uint64_t capacity) {
    std::uint64_t count = 0;
    std::set<std::string> seen;
    const auto add = [&](const std::string& name, bool folder) {
        if (count >= capacity || name.empty() || name.size() >= sizeof(out->name) || !seen.insert(name).second) return;
        std::DirEntry& entry = out[count++];
        entry = {};
        name.copy(entry.name, sizeof(entry.name) - 1);
        entry.inode = count;
        entry.type = folder ? std::FileType::Directory : std::FileType::Regular;
    };
    const bool virtualFolder = is_virtual_folder(path);
    if (virtualFolder) {
        const std::string prefix = path == "/" ? "/" : path + "/";
        std::lock_guard<std::mutex> guard(gLock);
        for (auto at = gVirtual.lower_bound(prefix); at != gVirtual.end() && starts(at->first, prefix); ++at) {
            const std::string rest = at->first.substr(prefix.size());
            const std::size_t slash = rest.find('/');
            add(rest.substr(0, slash), slash != std::string::npos);
        }
    }
    std::vector<std::wstring> folders;
    const std::wstring real = real_path(path);
    if (!real.empty()) folders.push_back(real);
    const bool desktop = path == home_path() + "/Desktop";
    if (desktop && !public_desktop().empty()) folders.push_back(public_desktop());
    bool listed = virtualFolder;
    for (const std::wstring& folder : folders) {
        WIN32_FIND_DATAW data;
        HANDLE find = FindFirstFileExW((folder + L"\\*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                       FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE) continue;
        listed = true;
        do {
            if (data.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
            std::wstring name = data.cFileName;
            if (name == L"." || name == L"..") continue;
            const bool isFolder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            std::size_t length = 0;
            if (desktop && !isFolder && hidden_ending(name, &length)) name.resize(length);
            add(narrow(name), isFolder);
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    return listed ? count : error(2);
}

void recycle(std::wstring path) {
    std::thread([path = std::move(path)]() mutable {
        path.push_back(L'\0');   // (the list ends with an empty name)
        SHFILEOPSTRUCTW operation = {};
        operation.wFunc = FO_DELETE;
        operation.pFrom = path.c_str();
        // Asks before anything the Recycle Bin cannot hold.
        operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING | FOF_SILENT;
        SHFileOperationW(&operation);
        mark_changed();
    }).detach();
}

std::uint64_t rename_path(const std::string& from, const std::string& to) {
    if (gOptions.snapshot) return error(30);
    std::wstring source = real_path(from);
    if (source.empty() || !exists(source)) return error(2);
    if (is_trash_path(to)) {
        recycle(source);
        return 0;
    }
    std::wstring target = real_path(to);
    if (target.empty()) return error(13);
    // The ending its name hides stays.
    const std::size_t slash = source.find_last_of(L'\\');
    const std::wstring name = source.substr(slash + 1);
    std::size_t length = 0;
    if (starts(from, home_path() + "/Desktop/") && hidden_ending(name, &length) &&
        !starts(from.substr(from.find_last_of('/') + 1), narrow(name))) {
        target += name.substr(length);
    }
    return MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_COPY_ALLOWED) ? 0 : error(13);   // (never over another)
}

}  // namespace

namespace {
std::atomic<bool> gDesktopChanged { false };
}

void watch_desktop_folder() {
    std::thread([] {
        HANDLE watches[2];
        DWORD count = 0;
        for (const std::wstring* folder : { &user_folders()[0].path, &public_desktop() }) {
            HANDLE watch = folder->empty() ? INVALID_HANDLE_VALUE
                                           : FindFirstChangeNotificationW(folder->c_str(), FALSE,
                                                                          FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
            if (watch != INVALID_HANDLE_VALUE) watches[count++] = watch;
        }
        while (count > 0) {
            const DWORD which = WaitForMultipleObjects(count, watches, FALSE, INFINITE) - WAIT_OBJECT_0;
            if (which >= count) return;
            ::Sleep(200);   // (many files at once)
            gDesktopChanged = true;
            mark_changed();
            if (!FindNextChangeNotification(watches[which])) return;
        }
    }).detach();
}

bool take_desktop_folder_changed() { return gDesktopChanged.exchange(false); }

std::string home_path() { return "/Users/" + account_name(); }

bool is_trash_path(const std::string& path) { return starts(path, home_path() + "/.local/share/Trash/files"); }

std::wstring real_path(const std::string& path) {
    std::string rest;
    if (under(path, "/System/Assets", &rest)) return assets_dir() + slashes(rest);
    if (under(path, "/Apps", &rest)) {
        return programs_dir().empty() ? std::wstring() : programs_dir() + L"Apps" + slashes(rest);
    }
    if (under(path, home_path(), &rest)) {
        std::string inner;
        if (under(rest, "/.config", &inner)) return state_dir() + L"\\config" + slashes(inner);
        if (under(rest, "/.local", &inner)) return state_dir() + L"\\local" + slashes(inner);
        if (under(rest, "/Desktop", &inner)) return desktop_file(inner);
        for (const Folder& folder : user_folders()) {
            if (!folder.path.empty() && under(rest, folder.name, &inner)) return folder.path + slashes(inner);
        }
        static const std::wstring profile = known_folder(FOLDERID_Profile);
        return profile + slashes(rest);
    }
    if (under(path, "/XTDrives", &rest) && rest.size() >= 2) {
        const char letter = rest[1];
        if (((letter | 32) >= 'a' && (letter | 32) <= 'z') && (rest.size() == 2 || rest[2] == '/')) {
            const std::wstring inner = slashes(rest.substr(2));
            return std::wstring(1, static_cast<wchar_t>(letter & ~32)) + L":" + (inner.empty() ? L"\\" : inner);
        }
    }
    return {};
}

std::string path_for(const std::wstring& real) {
    if (real.size() < 3 || real[1] != L':') return {};
    std::string rest = narrow(real.substr(2));
    std::replace(rest.begin(), rest.end(), '\\', '/');
    return "/XTDrives/" + narrow(real.substr(0, 1)) + rest;
}

void put_virtual(const std::string& path, std::string bytes) {
    std::lock_guard<std::mutex> guard(gLock);
    gVirtual[path] = std::make_shared<const std::string>(std::move(bytes));
}

void remove_virtual_tree(const std::string& prefix) {
    std::lock_guard<std::mutex> guard(gLock);
    for (auto at = gVirtual.lower_bound(prefix); at != gVirtual.end() && starts(at->first, prefix);) at = gVirtual.erase(at);
}

std::uint64_t file_call(std::Syscall call, std::uint64_t a, std::uint64_t b, std::uint64_t c, bool* handled) {
    using S = std::Syscall;
    *handled = true;
    const auto named = [&](std::uint64_t address) { return clean(pointer<const char>(address)); };
    switch (call) {
    case S::Open: return open_path(named(a), b);
    case S::Close: {
        OpenFile file;
        if (!take(a, &file)) return 0;   // (queues and services stay)
        if (file.file != INVALID_HANDLE_VALUE) CloseHandle(file.file);
        std::lock_guard<std::mutex> guard(gLock);
        gOpen.erase(a);
        return 0;
    }
    case S::Read: return read_file(a, pointer<void>(b), c);
    case S::Write: {
        OpenFile file;
        DWORD written = 0;
        if (!take(a, &file) || file.bytes) return error(9);
        return WriteFile(file.file, pointer<const void>(b), static_cast<DWORD>(c), &written, nullptr) ? written : error(28);
    }
    case S::Stat: return stat_path(named(a), pointer<std::Stat>(b));
    case S::Readdir: return list_folder(named(a), pointer<std::DirEntry>(b), c);
    case S::MmapFile: return map_file(pointer<const std::uint64_t>(a));
    case S::Rename: return rename_path(named(a), named(b));
    case S::Mkdir: {
        const std::wstring real = real_path(named(a));
        if (real.empty() || gOptions.snapshot) return error(13);
        return CreateDirectoryW(real.c_str(), nullptr) ? 0 : error(GetLastError() == ERROR_ALREADY_EXISTS ? 17 : 13);
    }
    default:
        *handled = false;
        return 0;
    }
}

}  // namespace host
