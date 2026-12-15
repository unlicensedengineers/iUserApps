// The native C library (plans/native-toolchain.md step 1): the same sysdeps
// built for native programs (meson system "zandex", ZANDEX_NATIVE). The kernel
// refuses native programs the posix-only calls (fork, exec, signals to others,
// the process-wide working directory, dup/fcntl/ioctl, epoll, eventfd), so
// every raw call goes through zandex_call here, which keeps POSIX's meaning in
// the process:
//   - the working directory is this library's (a path; relative paths are made
//     absolute before the kernel sees them), started from StartupInfo;
//   - dup, status flags, locks and terminal control are HandleControl's typed
//     operations;
//   - the fd table a spawner left comes from StartupInfo;
//   - signals are this process's own: handlers run on raise/kill of oneself, a
//     default fatal action exits with 128 + the signal, kill of another process
//     ends it through ProcessOpen + TaskKill;
//   - fork, epoll, eventfd and timers' signals are ENOSYS; exec is emulated by
//     the Execve sysdep (spawn, wait, exit with the child's status).
// Included by sysdeps.cpp after the raw syscall declarations; it then routes
// __do_syscallN through zandex_call by macro.
#pragma once

#ifdef ZANDEX_NATIVE

namespace zandex {

constexpr long kHandleControl = 1059;
constexpr long kStartupInfo = 1060;
constexpr long kProcessOpen = 1056;
constexpr long kTaskKill = 1041;
constexpr long kErrNoSys = 38, kErrInval = 22, kErrRange = 34, kErrNotTy = 25, kErrNameTooLong = 36,
               kErrNotDir = 20, kErrSrch = 3;
constexpr unsigned long kPathMax = 4096;

inline long raw(long n, long a, long b, long c, long d, long e) {
    return (__do_syscall5)(n, a, b, c, d, e);
}

// --- The working directory ----------------------------------------------
constinit char cwd[kPathMax] = {};
constinit int cwdLock = 0;

inline void lock() {
    while (__atomic_exchange_n(&cwdLock, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&cwdLock, __ATOMIC_RELAXED)) __builtin_ia32_pause();
    }
}
inline void unlock() { __atomic_store_n(&cwdLock, 0, __ATOMIC_RELEASE); }

inline unsigned long slen(const char* s) {
    unsigned long n = 0;
    while (s[n]) ++n;
    return n;
}

// Under the lock: the start directory the first time.
inline void cwd_init_locked() {
    if (cwd[0]) return;
    const long n = raw(kStartupInfo, 2, reinterpret_cast<long>(cwd), sizeof(cwd), 0, 0);
    if (n <= 0 || n >= static_cast<long>(sizeof(cwd)) || cwd[0] != '/') {
        cwd[0] = '/';
        cwd[1] = 0;
    }
}

// path as the kernel should see it: absolute (out holds it when joined), or
// null with *error set.
inline const char* absolute(const char* path, char* out, long* error) {
    if (!path || path[0] == '/' || path[0] == 0) return path;
    lock();
    cwd_init_locked();
    const unsigned long d = slen(cwd), p = slen(path);
    if (d + 1 + p + 1 > kPathMax) {
        unlock();
        *error = -kErrNameTooLong;
        return nullptr;
    }
    for (unsigned long i = 0; i < d; ++i) out[i] = cwd[i];
    unsigned long at = d;
    if (at == 0 || out[at - 1] != '/') out[at++] = '/';
    for (unsigned long i = 0; i <= p; ++i) out[at + i] = path[i];
    unlock();
    return out;
}

inline long do_getcwd(char* buffer, long size) {
    lock();
    cwd_init_locked();
    const unsigned long n = slen(cwd);
    long r = 0;
    if (size <= 0 || n + 1 > static_cast<unsigned long>(size)) {
        r = -kErrRange;
    } else {
        for (unsigned long i = 0; i <= n; ++i) buffer[i] = cwd[i];
    }
    unlock();
    return r;
}

inline long do_chdir(const char* path) {
    char joined[kPathMax];
    long error = 0;
    const char* p = absolute(path, joined, &error);
    if (!p) return error;
    if (!p[0]) return -2;   // ENOENT
    // Opened as a directory: it must be one, and the kernel names it canonically.
    const long h = raw(5 /*OPEN*/, reinterpret_cast<long>(p), 0200000 /*O_DIRECTORY*/, 0, 0, 0);
    if (h < 0 && h > -4096) return h;
    char canonical[kPathMax];
    const long n = raw(133 /*FD_PATH*/, h, reinterpret_cast<long>(canonical), sizeof(canonical) - 1, 0, 0);
    raw(6 /*CLOSE*/, h, 0, 0, 0, 0);
    const char* use = p;
    if (n > 0 && n < static_cast<long>(sizeof(canonical))) {
        canonical[n] = 0;
        use = canonical;
    }
    const unsigned long len = slen(use);
    if (len + 1 > kPathMax) return -kErrNameTooLong;
    lock();
    for (unsigned long i = 0; i <= len; ++i) cwd[i] = use[i];
    unlock();
    return 0;
}

// --- Signals, this process's own -----------------------------------------
struct Action {
    unsigned long handler, mask, flags, restorer;
};
constinit Action actions[65] = {};
// Each thread's own, as POSIX has it (one for the process made a signal some
// helper thread blocked look blocked in every thread, and posix_spawn then
// declined the direct spawn). A new thread starts with none blocked.
#ifdef MLIBC_BUILDING_RTLD
constinit unsigned long blockedMask = 0;   // kernel layout: signal N at bit N
#else
constinit __thread unsigned long blockedMask = 0;   // kernel layout: signal N at bit N
#endif

inline bool ignored_by_default(long sig) {
    return sig == 17 /*CHLD*/ || sig == 18 /*CONT*/ || sig == 23 /*URG*/ || sig == 28 /*WINCH*/ ||
           sig == 19 /*STOP*/ || sig == 20 /*TSTP*/ || sig == 21 /*TTIN*/ || sig == 22 /*TTOU*/;
}

inline long self_pid() { return raw(170 /*GETTGID*/, 0, 0, 0, 0, 0); }

inline long deliver_here(long sig) {
    if (sig == 0) return 0;
    if (sig < 1 || sig > 64) return -kErrInval;
    const Action a = actions[sig];
    if (a.handler == 1 /*SIG_IGN*/) return 0;
    if (a.handler == 0 /*SIG_DFL*/) {
        if (ignored_by_default(sig)) return 0;
        raw(2 /*EXIT*/, 128 + sig, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    if (a.flags & 4 /*SA_SIGINFO*/) {
        int info[32] = {};   // siginfo_t: si_signo, si_errno, si_code, then si_pid
        info[0] = static_cast<int>(sig);
        info[2] = -6;   // SI_TKILL
        info[4] = static_cast<int>(self_pid());
        reinterpret_cast<void (*)(int, void*, void*)>(a.handler)(static_cast<int>(sig), info, nullptr);
    } else {
        reinterpret_cast<void (*)(int)>(a.handler)(static_cast<int>(sig));
    }
    if (a.flags & 0x80000000UL /*SA_RESETHAND*/) actions[sig].handler = 0;
    return 0;
}

inline long do_kill(long pid, long sig) {
    const long me = self_pid();
    if (pid == 0 || pid == me || pid == -me) return deliver_here(sig);
    if (pid < 0) return -kErrSrch;   // no process groups
    const long h = raw(kProcessOpen, pid, 0, 0, 0, 0);
    if (h < 0 && h > -4096) return h;
    long r = 0;
    if (sig != 0 && !ignored_by_default(sig)) r = raw(kTaskKill, h, 0, 0, 0, 0);
    raw(6 /*CLOSE*/, h, 0, 0, 0, 0);
    return r;
}

inline long do_sigaction(long sig, const Action* act, Action* old) {
    if (sig < 1 || sig > 64 || ((sig == 9 || sig == 19) && act)) return -kErrInval;
    if (old) *old = actions[sig];
    if (act) actions[sig] = *act;
    return 0;
}

inline long do_sigprocmask(long how, const unsigned long* set, unsigned long* old) {
    if (old) *old = blockedMask;
    if (!set) return 0;
    switch (how) {
    case 0: blockedMask |= *set; break;    // SIG_BLOCK
    case 1: blockedMask &= ~*set; break;   // SIG_UNBLOCK
    case 2: blockedMask = *set; break;     // SIG_SETMASK
    default: return -kErrInval;
    }
    return 0;
}

// --- fcntl and ioctl as HandleControl -------------------------------------
inline long ctl(long handle, long op, long a = 0, long b = 0) {
    return raw(kHandleControl, handle, op, a, b, 0);
}

inline long do_fcntl(long handle, long cmd, long arg) {
    switch (cmd) {
    case 0:      // F_DUPFD
    case 1030: { // F_DUPFD_CLOEXEC: the caller registers it from arg up
        const long h = ctl(handle, 1);
        if (h >= 0 && cmd == 1030) ctl(h, 6, 1);
        return h;
    }
    case 1: return ctl(handle, 5);                  // F_GETFD
    case 2: return ctl(handle, 6, arg & 1);         // F_SETFD
    case 3: return ctl(handle, 3);                  // F_GETFL
    case 4: return ctl(handle, 4, arg);             // F_SETFL
    case 5: case 6: case 7: case 36: case 37: case 38:
        return ctl(handle, 7, cmd, arg);            // record locks
    case 0x494f4c4b: return ctl(handle, 7, 0, arg); // flock
    case 1032: return ctl(handle, 15);              // F_GETPIPE_SZ
    case 1031: return ctl(handle, 15);              // F_SETPIPE_SZ: what it is
    }
    return -kErrInval;
}

inline long do_ioctl(long handle, unsigned long request, long arg) {
    switch (request) {
    case 0x5401: return ctl(handle, 8, arg);        // TCGETS
    case 0x5402: return ctl(handle, 9, 0, arg);     // TCSETS
    case 0x5403: return ctl(handle, 9, 1, arg);     // TCSETSW
    case 0x5404: return ctl(handle, 9, 2, arg);     // TCSETSF
    case 0x5413: return ctl(handle, 10, arg);       // TIOCGWINSZ
    case 0x5414: return ctl(handle, 11, arg);       // TIOCSWINSZ
    case 0x541B: return ctl(handle, 12, arg);       // FIONREAD
    case 0x80045430: return ctl(handle, 13, arg);   // TIOCGPTN
    case 0x40045431: return ctl(handle, 14, arg);   // TIOCSPTLCK
    case 0x540E: return 0;                          // TIOCSCTTY: it is the session's
    }
    return -kErrNotTy;
}

// --- The router -------------------------------------------------------------
inline long call(long n, long a, long b, long c, long d, long e) {
    char p1[kPathMax], p2[kPathMax];
    long error = 0;
    auto fix = [&](long& arg, char* buffer) -> bool {
        const char* r = absolute(reinterpret_cast<const char*>(arg), buffer, &error);
        if (!r) return false;
        arg = reinterpret_cast<long>(r);
        return true;
    };
    switch (n) {
    // Paths: the first argument, the first two, the second, or the first when
    // the call names a path rather than a handle.
    case 5: case 35: case 100: case 120: case 32: case 33: case 34: case 99: case 123: case 42:
        if (!fix(a, p1)) return error;
        break;
    case 93: case 97:   // rename, link
        if (!fix(a, p1) || !fix(b, p2)) return error;
        break;
    case 98:            // symlink: the link's path, not its target
        if (!fix(b, p2)) return error;
        break;
    case 94: case 92:   // chmod, truncate (c: by handle)
        if (c == 0 && !fix(a, p1)) return error;
        break;
    case 121: case 122: // statfs, chown (b: by handle)
        if (b == 0 && !fix(a, p1)) return error;
        break;
    case 95:            // utime (d: by handle)
        if (d == 0 && !fix(a, p1)) return error;
        break;

    case 31: return do_getcwd(reinterpret_cast<char*>(a), b);
    case 30: return do_chdir(reinterpret_cast<const char*>(a));
    case 39: return 0;                                   // getppid: native processes have no parent
    case 36: return ctl(a, 1);                           // dup
    case 37: return ctl(a, 2, b);                        // dup2
    case 89: return do_fcntl(a, b, c);
    case 119: return do_ioctl(a, static_cast<unsigned long>(b), c);
    case 135: return raw(kStartupInfo, 1, a, b, 0, 0);   // the fd table a spawner left
    case 134: return 0;                                  // the stash for exec: unused
    case 11: return do_kill(a, b);
    case 176: {                                          // tgkill: only this process's threads
        if (a != self_pid()) return -kErrSrch;
        return deliver_here(c);
    }
    case 115: return do_sigaction(a, reinterpret_cast<const Action*>(b), reinterpret_cast<Action*>(c));
    case 101: return do_sigprocmask(a, reinterpret_cast<const unsigned long*>(b), reinterpret_cast<unsigned long*>(c));
    case 174: *reinterpret_cast<unsigned long*>(a) = 0; return 0;   // sigpending: nothing pends
    case 116: {                                          // sigaltstack: none is used
        if (b) {
            auto* out = reinterpret_cast<unsigned long*>(b);
            out[0] = 0; out[1] = 0; out[2] = 2 /*SS_DISABLE*/;
        }
        return 0;
    }
    case 8: case 9: case 173: case 175: case 146: case 147: case 190: case 191: case 21:
        return -kErrNoSys;   // fork, exec, sigsuspend, sigtimedwait, itimers, epoll, eventfd, sigreturn
    }
    return raw(n, a, b, c, d, e);
}

} // namespace zandex

#define __do_syscall0(n) zandex::call((n), 0, 0, 0, 0, 0)
#define __do_syscall1(n, a) zandex::call((n), (long)(a), 0, 0, 0, 0)
#define __do_syscall2(n, a, b) zandex::call((n), (long)(a), (long)(b), 0, 0, 0)
#define __do_syscall3(n, a, b, c) zandex::call((n), (long)(a), (long)(b), (long)(c), 0, 0)
#define __do_syscall4(n, a, b, c, d) zandex::call((n), (long)(a), (long)(b), (long)(c), (long)(d), 0)
#define __do_syscall5(n, a, b, c, d, e) zandex::call((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e))

#endif // ZANDEX_NATIVE
