#include <sys/types.h>

/* Ubuntu 16.04 x86_64 glibc 2.23 constants from <bits/stat.h> */
#define COMPAT_STAT_VER 1
#define COMPAT_MKNOD_VER 0

extern int __xstat(int ver, const char *path, void *buf);
extern int __lxstat(int ver, const char *path, void *buf);
extern int __fxstat(int ver, int fd, void *buf);
extern int __fxstatat(int ver, int dirfd, const char *path, void *buf, int flags);
extern int __xstat64(int ver, const char *path, void *buf);
extern int __lxstat64(int ver, const char *path, void *buf);
extern int __fxstat64(int ver, int fd, void *buf);
extern int __fxstatat64(int ver, int dirfd, const char *path, void *buf, int flags);
extern int __xmknod(int ver, const char *path, mode_t mode, dev_t *dev);
extern int __xmknodat(int ver, int dirfd, const char *path, mode_t mode, dev_t *dev);

int stat(const char *path, void *buf) {
    return __xstat(COMPAT_STAT_VER, path, buf);
}

int lstat(const char *path, void *buf) {
    return __lxstat(COMPAT_STAT_VER, path, buf);
}

int fstat(int fd, void *buf) {
    return __fxstat(COMPAT_STAT_VER, fd, buf);
}

int fstatat(int dirfd, const char *path, void *buf, int flags) {
    return __fxstatat(COMPAT_STAT_VER, dirfd, path, buf, flags);
}

int stat64(const char *path, void *buf) {
    return __xstat64(COMPAT_STAT_VER, path, buf);
}

int lstat64(const char *path, void *buf) {
    return __lxstat64(COMPAT_STAT_VER, path, buf);
}

int fstat64(int fd, void *buf) {
    return __fxstat64(COMPAT_STAT_VER, fd, buf);
}

int fstatat64(int dirfd, const char *path, void *buf, int flags) {
    return __fxstatat64(COMPAT_STAT_VER, dirfd, path, buf, flags);
}

int mknod(const char *path, mode_t mode, dev_t dev) {
    return __xmknod(COMPAT_MKNOD_VER, path, mode, &dev);
}

int mknodat(int dirfd, const char *path, mode_t mode, dev_t dev) {
    return __xmknodat(COMPAT_MKNOD_VER, dirfd, path, mode, &dev);
}
