// Native Zandex (ZANDEX_NATIVE): what Linux's C libraries give and mlibc keeps
// in options this build leaves out (its Linux option), as Rust's libc crate and
// rustix expect them on a Linux-like target. Zandex's file systems have no
// extended attributes, and there is no signalfd.
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/types.h>

extern "C" {

ssize_t getxattr(const char *, const char *, void *, size_t) { errno = ENOTSUP; return -1; }
ssize_t lgetxattr(const char *, const char *, void *, size_t) { errno = ENOTSUP; return -1; }
ssize_t fgetxattr(int, const char *, void *, size_t) { errno = ENOTSUP; return -1; }
int setxattr(const char *, const char *, const void *, size_t, int) { errno = ENOTSUP; return -1; }
int lsetxattr(const char *, const char *, const void *, size_t, int) { errno = ENOTSUP; return -1; }
int fsetxattr(int, const char *, const void *, size_t, int) { errno = ENOTSUP; return -1; }
ssize_t listxattr(const char *, char *, size_t) { errno = ENOTSUP; return -1; }
ssize_t llistxattr(const char *, char *, size_t) { errno = ENOTSUP; return -1; }
ssize_t flistxattr(int, char *, size_t) { errno = ENOTSUP; return -1; }
int removexattr(const char *, const char *) { errno = ENOTSUP; return -1; }
int lremovexattr(const char *, const char *) { errno = ENOTSUP; return -1; }
int fremovexattr(int, const char *) { errno = ENOTSUP; return -1; }

int signalfd(int, const sigset_t *, int) { errno = ENOSYS; return -1; }

int posix_spawnattr_getflags(const posix_spawnattr_t *__restrict attr, short *__restrict flags) {
	*flags = (short)attr->__flags;
	return 0;
}
int posix_spawnattr_getpgroup(const posix_spawnattr_t *__restrict attr, pid_t *__restrict pgroup) {
	*pgroup = attr->__pgrp;
	return 0;
}
int posix_spawnattr_getsigdefault(const posix_spawnattr_t *__restrict attr, sigset_t *__restrict set) {
	*set = attr->__def;
	return 0;
}
int posix_spawnattr_getsigmask(const posix_spawnattr_t *__restrict attr, sigset_t *__restrict set) {
	*set = attr->__mask;
	return 0;
}

}
