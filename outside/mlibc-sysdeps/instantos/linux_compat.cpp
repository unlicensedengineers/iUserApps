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

// inotify: no file change notification in the kernel yet (sys/inotify.h).
EXPORT int inotify_init(void) {
    errno = ENOSYS;
    return -1;
}
EXPORT int inotify_init1(int) {
    errno = ENOSYS;
    return -1;
}
EXPORT int inotify_add_watch(int, const char*, unsigned int) {
    errno = ENOSYS;
    return -1;
}
EXPORT int inotify_rm_watch(int, int) {
    errno = ENOSYS;
    return -1;
}

// getifaddrs (ifaddrs.h): the loopback, and the network interface when it has
// an address, which is the one a UDP socket would send from.
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>

struct ifaddrs {
    struct ifaddrs* ifa_next;
    char* ifa_name;
    unsigned int ifa_flags;
    struct sockaddr* ifa_addr;
    struct sockaddr* ifa_netmask;
    struct sockaddr* ifa_broadaddr;
    void* ifa_data;
};

namespace {
struct IfEntry {
    struct ifaddrs ifa;
    char name[16];
    struct sockaddr_in addr, mask;
};
IfEntry* make_if(const char* name, unsigned int flags, uint32_t addr, uint32_t mask) {
    auto* e = static_cast<IfEntry*>(calloc(1, sizeof(IfEntry)));
    if (!e) return nullptr;
    strncpy(e->name, name, sizeof(e->name) - 1);
    e->addr.sin_family = AF_INET;
    e->addr.sin_addr.s_addr = addr;
    e->mask.sin_family = AF_INET;
    e->mask.sin_addr.s_addr = mask;
    e->ifa.ifa_name = e->name;
    e->ifa.ifa_flags = flags;
    e->ifa.ifa_addr = reinterpret_cast<struct sockaddr*>(&e->addr);
    e->ifa.ifa_netmask = reinterpret_cast<struct sockaddr*>(&e->mask);
    return e;
}
}

EXPORT int getifaddrs(struct ifaddrs** list) {
    IfEntry* lo = make_if("lo", IFF_UP | IFF_RUNNING | IFF_LOOPBACK, htonl(INADDR_LOOPBACK), htonl(0xff000000));
    if (!lo) {
        errno = ENOMEM;
        return -1;
    }
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s >= 0) {
        struct sockaddr_in to {}, own {};
        to.sin_family = AF_INET;
        to.sin_port = htons(9);
        to.sin_addr.s_addr = htonl(0x08080808);
        socklen_t len = sizeof(own);
        if (connect(s, reinterpret_cast<struct sockaddr*>(&to), sizeof(to)) == 0 &&
            getsockname(s, reinterpret_cast<struct sockaddr*>(&own), &len) == 0 && own.sin_addr.s_addr != 0 &&
            own.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
            if (IfEntry* eth = make_if("eth0", IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST, own.sin_addr.s_addr,
                                       htonl(0xffffff00))) {
                lo->ifa.ifa_next = &eth->ifa;
            }
        }
        close(s);
    }
    *list = &lo->ifa;
    return 0;
}

EXPORT void freeifaddrs(struct ifaddrs* list) {
    while (list) {
        struct ifaddrs* next = list->ifa_next;
        free(list);   // the entry starts with its ifaddrs
        list = next;
    }
}
