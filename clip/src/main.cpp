// clip: the system clipboard from the command line (<instantos/clipboard.h>).
//
//   cmd | clip [-t MIME]         copies what comes in (text/plain unless -t)
//   clip -o [-t MIME] [-n N]     writes the clipboard out (-n: the Nth newest
//                                of the history, 1 the clipboard)
//   clip -l                      the history, newest first
//   clip -c                      forgets everything
//
// e.g. `clip -o -t image/png > shot.png` saves the last screenshot.

#include <cstdint.hpp>
#include <cstring.hpp>
#include <memory.hpp>
#include <syscall.hpp>
#include <instantos/clipboard.h>

namespace {

constexpr std::uint64_t kFail = static_cast<std::uint64_t>(-1);

void out(const char* text) { std::write(1, text, std::strlen(text)); }
void err(const char* text) { std::write(2, text, std::strlen(text)); }

void out_number(std::uint64_t v) {
    char digits[24];
    int k = 0;
    do { digits[k++] = static_cast<char>('0' + v % 10); v /= 10; } while (v && k < 23);
    char text[24];
    for (int i = 0; i < k; ++i) text[i] = digits[k - 1 - i];
    text[k] = '\0';
    out(text);
}

int usage() {
    err("usage: clip [-t MIME]  |  clip -o [-t MIME] [-n N]  |  clip -l  |  clip -c\n");
    return 2;
}

bool parse_number(const char* text, std::uint32_t* value) {
    std::uint32_t v = 0;
    if (!text || !*text) return false;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + static_cast<std::uint32_t>(*p - '0');
    }
    *value = v;
    return true;
}

int copy_in(const char* mime) {
    std::size_t capacity = 64 * 1024, size = 0;
    auto* data = static_cast<char*>(std::malloc(capacity));
    if (!data) return 1;
    for (;;) {
        if (size == capacity) {
            if (capacity >= IC_MAX_ENTRY_BYTES) {
                err("clip: more than the clipboard holds\n");
                std::free(data);
                return 1;
            }
            auto* grown = static_cast<char*>(std::malloc(capacity * 2));
            if (!grown) {
                std::free(data);
                return 1;
            }
            std::memcpy(grown, data, size);
            std::free(data);
            data = grown;
            capacity *= 2;
        }
        const std::uint64_t n = std::read(0, data + size, capacity - size);
        if (n == kFail || n == 0) break;
        size += n;
    }
    ic_format format;
    format.mime = mime;
    format.data = data;
    format.size = size;
    const std::int64_t id = ic_set(&format, 1);
    std::free(data);
    if (id < 0) {
        err("clip: the clipboard refused it\n");
        return 1;
    }
    return 0;
}

int paste_out(const char* mime, std::uint32_t nth) {
    std::uint64_t id = 0;
    if (nth > 1) {
        ic_entry entries[IC_MAX_HISTORY];
        const std::int64_t count = ic_list(entries, IC_MAX_HISTORY);
        if (count < static_cast<std::int64_t>(nth)) {
            err("clip: no such entry\n");
            return 1;
        }
        id = entries[nth - 1].id;
    }
    const std::int64_t size = ic_get(id, mime, nullptr, 0);
    if (size < 0) {
        err(mime ? "clip: the clipboard has nothing of that type\n" : "clip: the clipboard is empty\n");
        return 1;
    }
    auto* data = static_cast<char*>(std::malloc(static_cast<std::size_t>(size) + 1));
    if (!data) return 1;
    const std::int64_t got = ic_get(id, mime, data, static_cast<std::uint64_t>(size));
    if (got > 0) {
        std::uint64_t done = 0;
        while (done < static_cast<std::uint64_t>(got)) {
            const std::uint64_t n = std::write(1, data + done, static_cast<std::uint64_t>(got) - done);
            if (n == kFail || n == 0) break;
            done += n;
        }
    }
    std::free(data);
    return got >= 0 ? 0 : 1;
}

int list() {
    ic_entry entries[IC_MAX_HISTORY];
    const std::int64_t count = ic_list(entries, IC_MAX_HISTORY);
    if (count <= 0) {
        out("(the clipboard is empty)\n");
        return 0;
    }
    for (std::int64_t i = 0; i < count && i < IC_MAX_HISTORY; ++i) {
        const ic_entry& e = entries[i];
        out_number(static_cast<std::uint64_t>(i + 1));
        out(". ");
        out(e.source);
        for (std::uint32_t f = 0; f < e.format_count; ++f) {
            out(f == 0 ? "  " : ", ");
            out(e.mimes[f]);
            out(" (");
            out_number(e.sizes[f]);
            out(" bytes)");
        }
        if (e.preview[0]) {
            out("  \"");
            for (const char* p = e.preview; *p && *p != '\n' && p - e.preview < 60; ++p) {
                std::write(1, p, 1);
            }
            out("\"");
        }
        out("\n");
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* mime = nullptr;
    bool output = false, listing = false, clear = false;
    std::uint32_t nth = 1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-o") == 0) {
            output = true;
        } else if (std::strcmp(argv[i], "-l") == 0) {
            listing = true;
        } else if (std::strcmp(argv[i], "-c") == 0) {
            clear = true;
        } else if (std::strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            mime = argv[++i];
        } else if (std::strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            if (!parse_number(argv[++i], &nth) || nth == 0) return usage();
        } else {
            return usage();
        }
    }
    if (listing) return list();
    if (clear) return ic_clear() < 0 ? 1 : 0;
    if (output) return paste_out(mime, nth);
    return copy_in(mime ? mime : "text/plain");
}
