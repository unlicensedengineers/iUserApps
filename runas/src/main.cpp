// runas: starts a program as an account (the compositor's way of starting
// apps for whoever signed in; it runs as root).
//
//   runas USER PROGRAM [ARGS...]
//
// Takes the account's uid and gid, sets HOME, USER, LOGNAME, SHELL and PATH
// (keeping TERM, and LANG, which is en_US.UTF-8 when nothing set it: text is
// UTF-8 everywhere, and the C library's plain "C" locale tells programs such as
// curses otherwise) and starts the program in the home folder (process_spawn:
// runas is native, so it no longer becomes the program with exec).
#include <cstring.hpp>
#include <instantos/accounts.h>
#include <stdlib.h>
#include <syscall.hpp>
#include <zandex/process.h>

namespace {

constexpr std::uint64_t kFail = static_cast<std::uint64_t>(-1);

void err(const char* a, const char* b = "") {
    std::write(2, "runas: ", 7);
    std::write(2, a, std::strlen(a));
    std::write(2, b, std::strlen(b));
    std::write(2, "\n", 1);
}

void make(char* out, std::size_t size, const char* key, const char* value) {
    std::size_t n = 0;
    for (const char* p = key; *p && n + 1 < size; ++p) out[n++] = *p;
    if (n + 1 < size) out[n++] = '=';
    for (const char* p = value; p && *p && n + 1 < size; ++p) out[n++] = *p;
    out[n] = '\0';
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        err("usage: runas USER PROGRAM [ARGS...]");
        return 2;
    }
    ac_account account;
    if (ac_find_name(argv[1], &account) != 0) {
        err("no account called ", argv[1]);
        return 1;
    }
    if (std::setgid(account.gid) == kFail || std::setuid(account.uid) == kFail) {
        err("cannot become ", argv[1]);
        return 1;
    }
    static char home[160], user[64], logname[64], shell[64], path[288], lang[64], term[64];
    make(home, sizeof(home), "HOME", account.home);
    make(user, sizeof(user), "USER", account.name);
    make(logname, sizeof(logname), "LOGNAME", account.name);
    make(shell, sizeof(shell), "SHELL", "/bin/bash");
    // ~/.local/bin first: the Store installs an account's own programs there.
    static char dirs[224];
    std::size_t d = 0;
    for (const char* c = account.home; *c && d + 80 < sizeof(dirs); ++c) dirs[d++] = *c;
    for (const char* c = "/.local/bin:/usr/local/bin:/usr/local/sbin:/usr/bin:/usr/sbin:/bin:/sbin";
         *c && d + 1 < sizeof(dirs); ++c) dirs[d++] = *c;
    dirs[d] = '\0';
    make(path, sizeof(path), "PATH", dirs);
    const char* env[8] = { home, user, logname, shell, path, nullptr, nullptr, nullptr };
    int n = 5;
    const char* l = getenv("LANG");
    make(lang, sizeof(lang), "LANG", l && l[0] ? l : "en_US.UTF-8");
    env[n++] = lang;
    if (const char* t = getenv("TERM")) {
        make(term, sizeof(term), "TERM", t);
        env[n++] = term;
    }
    // The program gets our stdin, stdout and stderr (those we have), starts in
    // the home folder, and runs on after us.
    zdex_handle_t stdio[3];
    for (int i = 0; i < 3; ++i) {
        const zdex_handle_t h = (static_cast<zdex_handle_t>(ZDEX_TYPE_FILE) << 48) | static_cast<zdex_handle_t>(i);
        zdex_handle_info info;
        stdio[i] = zdex_handle_get_info(h, &info) >= 0 ? h : ZDEX_HANDLE_INVALID;
    }
    const std::int64_t process = zdex_spawn_stdio(argv[2], const_cast<const char* const*>(argv + 2), env,
                                                  stdio[0], stdio[1], stdio[2], account.home);
    if (process < 0) {
        err("cannot start ", argv[2]);
        return 127;
    }
    zdex_handle_close(static_cast<zdex_handle_t>(process));
    return 0;
}
