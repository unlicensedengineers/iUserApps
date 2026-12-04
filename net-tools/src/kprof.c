// kprof: the kernel's sampling profiler (the root-only Profile syscall).
//
//   kprof start [SAMPLES]          start sampling every CPU about once a millisecond
//   kprof stop [FILE]              stop, and write the samples to FILE (default stdout)
//   kprof run SECONDS [FILE]       start, wait, stop and write
//
// Each line is one sample: "u PID CPU FILE OFFSET" (in a program: the file mapped
// there and the offset in it), "k PID CPU SYSCALL RIP" (in the kernel, serving
// that syscall; 9999 for none) or "i CPU" (idle). tools/kprof/report.py names
// the functions and adds them up.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "instantos_net.h"

enum { kStart = 0, kStop = 1, kRead = 2 };

static int fail(const char* what, long r) {
    fprintf(stderr, "kprof: %s: %s\n", what, r == -EACCES || r == -EPERM ? "root only" : strerror((int)-r));
    return 1;
}

static int dump(const char* path) {
    FILE* out = path ? fopen(path, "w") : stdout;
    if (!out) {
        perror(path);
        return 1;
    }
    static char buffer[1 << 20];
    for (;;) {
        long n = instantos_syscall(INSTANTOS_SYS_PROFILE, kRead, (long)buffer, sizeof(buffer));
        if (n < 0) return fail("read", n);
        if (n == 0) break;
        fwrite(buffer, 1, (size_t)n, out);
    }
    if (path) fclose(out);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "start") == 0) {
        long r = instantos_syscall(INSTANTOS_SYS_PROFILE, kStart, argc > 2 ? atol(argv[2]) : 0, 0);
        return r < 0 ? fail("start", r) : 0;
    }
    if (argc >= 2 && strcmp(argv[1], "stop") == 0) {
        long r = instantos_syscall(INSTANTOS_SYS_PROFILE, kStop, 0, 0);
        if (r < 0) return fail("stop", r);
        fprintf(stderr, "kprof: %ld samples\n", r);
        return dump(argc > 2 ? argv[2] : NULL);
    }
    if (argc >= 3 && strcmp(argv[1], "run") == 0) {
        long r = instantos_syscall(INSTANTOS_SYS_PROFILE, kStart, 0, 0);
        if (r < 0) return fail("start", r);
        sleep((unsigned)atoi(argv[2]));
        r = instantos_syscall(INSTANTOS_SYS_PROFILE, kStop, 0, 0);
        if (r < 0) return fail("stop", r);
        fprintf(stderr, "kprof: %ld samples\n", r);
        return dump(argc > 3 ? argv[3] : NULL);
    }
    fprintf(stderr, "usage: kprof start [SAMPLES] | stop [FILE] | run SECONDS [FILE]\n");
    return 2;
}
