// setting: the settings store from the shell (<instantos/settings.h>).
//
//   setting                    every setting, "key=value" a line
//   setting get KEY            its value (exit 1 when there is none)
//   setting set KEY VALUE...   sets it (the words joined by spaces)
//   setting delete KEY         forgets it
//   setting clear PREFIX       forgets every key starting with PREFIX
//   setting where              where they are kept
#include <cstring.hpp>
#include <instantos/settings.h>
#include <syscall.hpp>

namespace {

void out(const char* text) { std::write(1, text, std::strlen(text)); }
void err(const char* text) { std::write(2, text, std::strlen(text)); }

int usage() {
    err("usage: setting [get KEY | set KEY VALUE... | delete KEY | clear PREFIX | where]\n");
    return 2;
}

int failed(int status) {
    err(status == IS_ERR_NO_SERVICE ? "setting: settings-manager is not running\n"
        : status == IS_ERR_INVALID  ? "setting: keys are a-z, 0-9, '.', '-' and '_'; values have no newlines\n"
        : status == IS_ERR_TOO_LONG ? "setting: the key or value is too long\n"
        : status == IS_ERR_NO_SPACE ? "setting: the store is full\n"
                                    : "setting: failed\n");
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const is_region* region = is_region_get();
    if (!region) return failed(IS_ERR_NO_SERVICE);
    if (argc < 2) {
        // A consistent copy of the page.
        static char text[IS_REGION_BYTES];
        for (;;) {
            const int32_t before = region->seq;
            if (before & 1) continue;
            std::uint32_t bytes = region->bytes;
            if (bytes > sizeof(region->text)) bytes = sizeof(region->text);
            std::memcpy(text, region->text, bytes);
            if (region->seq == before) {
                std::write(1, text, bytes);
                return 0;
            }
        }
    }
    const char* command = argv[1];
    if (!std::strcmp(command, "where")) {
        out(is_persistent() ? "/config/settings.conf\n" : "memory (the live image: until the restart)\n");
        return 0;
    }
    if (argc < 3) return usage();
    if (!std::strcmp(command, "get")) {
        char value[IS_VALUE_MAX];
        const int n = is_get(argv[2], value, sizeof(value));
        if (n < 0) return n == IS_ERR_NOT_FOUND ? 1 : failed(n);
        out(value);
        out("\n");
        return 0;
    }
    if (!std::strcmp(command, "set")) {
        if (argc < 4) return usage();
        char value[IS_VALUE_MAX] = {};
        std::size_t n = 0;
        for (int i = 3; i < argc; ++i) {
            for (const char* c = argv[i]; *c && n + 2 < sizeof(value); ++c) value[n++] = *c;
            if (i + 1 < argc && n + 2 < sizeof(value)) value[n++] = ' ';
        }
        const int status = is_set(argv[2], value);
        return status == IS_OK ? 0 : failed(status);
    }
    if (!std::strcmp(command, "delete")) {
        const int status = is_delete(argv[2]);
        return status == IS_OK ? 0 : status == IS_ERR_NOT_FOUND ? 1 : failed(status);
    }
    if (!std::strcmp(command, "clear")) {
        const int status = is_delete_prefix(argv[2]);
        return status == IS_OK ? 0 : failed(status);
    }
    return usage();
}
