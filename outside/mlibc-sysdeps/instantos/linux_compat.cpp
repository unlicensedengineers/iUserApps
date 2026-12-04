// Linux calls programs expect from a libc on Linux and mlibc does not have
// (its linux option, which needs sysdeps InstantOS lacks, is off). Their
// headers are tools/ladybird-port/include.
#include <errno.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

#define EXPORT extern "C" [[gnu::visibility("default")]]

// struct statfs: tools/ladybird-port/include/sys/statfs.h.
struct statfs {
    unsigned long f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int f_fsid[2];
    unsigned long f_namelen, f_frsize, f_flags, f_spare[4];
};

namespace {
void from_statvfs(const struct statvfs& v, struct statfs* out) {
    memset(out, 0, sizeof(*out));
    out->f_type = v.f_fsid;   // the kernel's file system type
    out->f_bsize = v.f_bsize;
    out->f_frsize = v.f_frsize;
    out->f_blocks = v.f_blocks;
    out->f_bfree = v.f_bfree;
    out->f_bavail = v.f_bavail;
    out->f_files = v.f_files;
    out->f_ffree = v.f_ffree;
    out->f_namelen = v.f_namemax;
}
}

EXPORT int statfs(const char* path, struct statfs* out) {
    struct statvfs v;
    if (statvfs(path, &v) != 0) return -1;
    from_statvfs(v, out);
    return 0;
}

EXPORT int fstatfs(int fd, struct statfs* out) {
    struct statvfs v;
    if (fstatvfs(fd, &v) != 0) return -1;
    from_statvfs(v, out);
    return 0;
}

EXPORT ssize_t getrandom(void* buffer, size_t length, unsigned int) {
    auto* p = static_cast<unsigned char*>(buffer);
    for (size_t done = 0; done < length;) {
        const size_t n = length - done > 256 ? 256 : length - done;
        if (getentropy(p + done, n) != 0) return -1;
        done += n;
    }
    return static_cast<ssize_t>(length);
}

// A copy through a buffer. What was read and cannot be written is read again
// with the next call: the input's offset only moves past what went out.
EXPORT ssize_t sendfile(int out, int in, off_t* offset, size_t count) {
    char buffer[16384];
    off_t from = offset ? *offset : lseek(in, 0, SEEK_CUR);
    if (from < 0) return -1;
    size_t total = 0;
    while (total < count) {
        const size_t want = count - total > sizeof(buffer) ? sizeof(buffer) : count - total;
        const ssize_t got = pread(in, buffer, want, from);
        if (got < 0 && total == 0) return -1;
        if (got <= 0) break;
        const ssize_t sent = write(out, buffer, static_cast<size_t>(got));
        if (sent < 0 && total == 0) return -1;
        if (sent < 0) break;
        from += sent;
        total += static_cast<size_t>(sent);
        if (sent < got) break;
    }
    if (offset) {
        *offset = from;
    } else {
        lseek(in, from, SEEK_SET);
    }
    return static_cast<ssize_t>(total);
}

// Not there: callers (Rust's std::io::copy) read and write instead.
EXPORT ssize_t splice(int, off_t*, int, off_t*, size_t, unsigned int) {
    errno = ENOSYS;
    return -1;
}

// No memory protection keys: programs fall back to mprotect.
EXPORT int pkey_alloc(unsigned int, unsigned int) {
    errno = ENOSYS;
    return -1;
}
EXPORT int pkey_free(int) {
    errno = ENOSYS;
    return -1;
}
EXPORT int pkey_mprotect(void*, size_t, int, int) {
    errno = ENOSYS;
    return -1;
}
EXPORT int pkey_set(int, unsigned int) {
    errno = ENOSYS;
    return -1;
}
