// runas: starts a program as an account (the compositor's way of starting
// apps for whoever signed in; it runs as root).
//
//   runas USER PROGRAM [ARGS...]
//
// Takes the account's uid and gid, sets HOME, USER, LOGNAME, SHELL and PATH
// (keeping TERM, and LANG, which is en_US.UTF-8 when nothing set it: text is
// UTF-8 everywhere, and the C library's plain "C" locale tells programs such as
// curses otherwise), goes to the home folder and becomes the program.
#include <cstring.hpp>
#include <instantos/accounts.h>
#include <stdlib.h>
#include <syscall.hpp>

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
    _syscall_impl(static_cast<std::uint64_t>(std::Syscall::Chdir), reinterpret_cast<std::uint64_t>(account.home));
    std::exec(argv[2], const_cast<const char* const*>(argv + 2), env);
    err("cannot start ", argv[2]);
    return 127;
}
