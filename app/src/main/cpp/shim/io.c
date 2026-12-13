/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Intercepts file system, memory, and raw syscalls to route virtual hardware into the Broker.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include "shim/internal.h"
#include "shim/log.h"
#include "shim/v4l2/v4l2.h"

#ifdef __ANDROID__
typedef int ioctl_req_t;
#else
typedef unsigned long ioctl_req_t;
#endif

#define LOGI(...) SHIM_LOGI("vSouchi:ShimIO", __VA_ARGS__)

/* Linux getdents64 record layout used by the raw syscall interface. */
struct shim_linux_dirent64 {
    unsigned long long d_ino;
    long long d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

int g_vsouchi_fds[MAX_SHIM_FDS] = {0};
ShimHandle *g_vsouchi_handles[MAX_SHIM_FDS] = {NULL};
int g_vsouchi_fd_flags[MAX_SHIM_FDS] = {0};
static pthread_mutex_t g_handles_mutex = PTHREAD_MUTEX_INITIALIZER;

static const ShimSubsystemOps *g_subsystems[MAX_SHIM_SUBSYSTEMS];
static int g_subsystem_count = 0;

int (*real_open)(const char *pathname, int flags, ...) = NULL;
int (*real_open64)(const char *pathname, int flags, ...) = NULL;
int (*real_openat)(int dirfd, const char *pathname, int flags, ...) = NULL;
int (*real_openat64)(int dirfd, const char *pathname, int flags, ...) = NULL;
int (*real_stat)(const char *pathname, struct stat *statbuf) = NULL;
int (*real_stat64)(const char *pathname, struct stat64 *statbuf) = NULL;
int (*real_lstat)(const char *pathname, struct stat *statbuf) = NULL;
int (*real_lstat64)(const char *pathname, struct stat64 *statbuf) = NULL;
int (*real_fstat)(int fd, struct stat *statbuf) = NULL;
int (*real_fstat64)(int fd, struct stat64 *statbuf) = NULL;
int (*real_fstatat)(int dirfd, const char *pathname, struct stat *statbuf, int flags) = NULL;
int (*real_fstatat64)(int dirfd, const char *pathname, struct stat64 *statbuf, int flags) = NULL;
int (*real_access)(const char *pathname, int mode) = NULL;
DIR *(*real_opendir)(const char *name) = NULL;
#if !defined(__GLIBC__) || defined(__LP64__)
struct dirent *(*real_readdir)(DIR *dirp) = NULL;
#endif
#if defined(__GLIBC__)
struct dirent64 *(*real_readdir64)(DIR *dirp) = NULL;
#endif
long (*real_syscall)(long number, ...) = NULL;
int (*real_close)(int fd) = NULL;
int (*real_ioctl)(int fd, ioctl_req_t request, ...) = NULL;
void *(*real_mmap)(void *addr, size_t length, int prot, int flags, int fd, off_t offset) = NULL;
void *(*real_mmap64)(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) = NULL;
int (*real_poll)(struct pollfd *fds, nfds_t nfds, int timeout) = NULL;
int (*real_select)(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout) = NULL;
int (*real_pselect)(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, const struct timespec *timeout, const sigset_t *sigmask) = NULL;
FILE *(*real_fopen)(const char *pathname, const char *mode) = NULL;
FILE *(*real_fopen64)(const char *pathname, const char *mode) = NULL;
ssize_t (*real_readlink)(const char *pathname, char *buf, size_t bufsiz) = NULL;
ssize_t (*real_readlinkat)(int dirfd, const char *pathname, char *buf, size_t bufsiz) = NULL;
int (*real_dup)(int oldfd) = NULL;
int (*real_dup2)(int oldfd, int newfd) = NULL;
int (*real_dup3)(int oldfd, int newfd, int flags) = NULL;

int shim_register_subsystem(const ShimSubsystemOps *ops) {
    if (!ops || g_subsystem_count >= MAX_SHIM_SUBSYSTEMS) {
        return -1;
    }
    g_subsystems[g_subsystem_count++] = ops;
    return 0;
}

int shim_fd_has_event(int fd) {
    ShimHandle *h = shim_get_handle(fd);
    if (!h) return 0;
    int has = 0;
    if (h->ops && h->ops->has_event) {
        has = h->ops->has_event(fd);
    }
    shim_put_handle(h);
    return has;
}

static int shim_any_subsystem_is_path(const char *pathname) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->is_path && g_subsystems[i]->is_path(pathname)) {
            return 1;
        }
    }
    return 0;
}

void shim_clear_handle_memfds(ShimHandle *h) {
    if (!h) return;
    for (int i = 0; i < MAX_SHIM_MEMFDS; i++) {
        if (h->memfds[i] >= 0) {
            if (real_close) real_close(h->memfds[i]);
            else close(h->memfds[i]);
            h->memfds[i] = -1;
        }
    }
}

void shim_register_handle(int fd, ShimHandle *h, int flags) {
    if (fd < 0 || fd >= MAX_SHIM_FDS || !h) return;
    pthread_mutex_lock(&g_handles_mutex);
    g_vsouchi_handles[fd] = h;
    g_vsouchi_fds[fd] = 1;
    g_vsouchi_fd_flags[fd] = flags;
    pthread_mutex_unlock(&g_handles_mutex);
}

ShimHandle *shim_get_handle(int fd) {
    if (fd < 0 || fd >= MAX_SHIM_FDS) return NULL;
    pthread_mutex_lock(&g_handles_mutex);
    ShimHandle *h = g_vsouchi_handles[fd];
    if (h) {
        h->refcount++;
    }
    pthread_mutex_unlock(&g_handles_mutex);
    return h;
}

void shim_put_handle(ShimHandle *h) {
    if (!h) return;
    int destroy = 0;
    pthread_mutex_lock(&g_handles_mutex);
    h->refcount--;
    if (h->refcount <= 0) {
        destroy = 1;
    }
    pthread_mutex_unlock(&g_handles_mutex);

    if (destroy) {
        pthread_mutex_lock(&h->lock);
        if (h->broker_fd >= 0) {
            if (real_close) real_close(h->broker_fd);
            else close(h->broker_fd);
            h->broker_fd = -1;
        }
        shim_clear_handle_memfds(h);
        pthread_mutex_unlock(&h->lock);
        pthread_mutex_destroy(&h->lock);
        free(h);
    }
}

/*
 * Keep this guard in zero-initialized global storage, not TLS: Bionic may
 * enter the preloaded __openat symbol before the dynamic TLS vector is ready.
 * Accessing a TLS variable at that stage can crash the process before main().
 */
#if defined(__ANDROID__)
static volatile int g_init_pointers_active;
#endif

__attribute__((constructor)) void init_pointers(void) {
    if (real_open) return;
#if defined(__ANDROID__)
    if (g_init_pointers_active) return;
    g_init_pointers_active = 1;
#endif
    real_open = dlsym(RTLD_NEXT, "open");
    real_open64 = dlsym(RTLD_NEXT, "open64");
    real_openat = dlsym(RTLD_NEXT, "openat");
    real_openat64 = dlsym(RTLD_NEXT, "openat64");
    real_stat = dlsym(RTLD_NEXT, "stat");
    real_stat64 = dlsym(RTLD_NEXT, "stat64");
    real_lstat = dlsym(RTLD_NEXT, "lstat");
    real_lstat64 = dlsym(RTLD_NEXT, "lstat64");
    real_fstat = dlsym(RTLD_NEXT, "fstat");
    real_fstat64 = dlsym(RTLD_NEXT, "fstat64");
    real_fstatat = dlsym(RTLD_NEXT, "fstatat");
    real_fstatat64 = dlsym(RTLD_NEXT, "fstatat64");
    real_access = dlsym(RTLD_NEXT, "access");
    real_opendir = dlsym(RTLD_NEXT, "opendir");
#if !defined(__GLIBC__) || defined(__LP64__)
    real_readdir = dlsym(RTLD_NEXT, "readdir");
#endif
#if defined(__GLIBC__)
    real_readdir64 = dlsym(RTLD_NEXT, "readdir64");
#endif
    real_syscall = dlsym(RTLD_NEXT, "syscall");
    real_close = dlsym(RTLD_NEXT, "close");
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    real_mmap = dlsym(RTLD_NEXT, "mmap");
    real_mmap64 = dlsym(RTLD_NEXT, "mmap64");
    real_poll = dlsym(RTLD_NEXT, "poll");
    real_select = dlsym(RTLD_NEXT, "select");
    real_pselect = dlsym(RTLD_NEXT, "pselect");
    real_readlink = dlsym(RTLD_NEXT, "readlink");
    real_readlinkat = dlsym(RTLD_NEXT, "readlinkat");
    real_fopen = dlsym(RTLD_NEXT, "fopen");
    real_fopen64 = dlsym(RTLD_NEXT, "fopen64");
    real_dup = dlsym(RTLD_NEXT, "dup");
    real_dup2 = dlsym(RTLD_NEXT, "dup2");
    real_dup3 = dlsym(RTLD_NEXT, "dup3");
#if defined(__ANDROID__)
    g_init_pointers_active = 0;
#endif
}

/* Directory interceptors */
DIR *opendir(const char *name) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->opendir) {
            DIR *vdir = g_subsystems[i]->opendir(name);
            if (vdir) return vdir;
        }
    }
    return real_opendir ? real_opendir(name) : NULL;
}

/* Rewrite virtual video socket entries before V4L2 enumerators inspect d_type. */
#if !defined(__GLIBC__) || defined(__LP64__)
struct dirent *readdir(DIR *dirp) {
    init_pointers();
    struct dirent *entry = real_readdir ? real_readdir(dirp) : NULL;
    if (entry) shim_v4l2_fix_dirent(dirfd(dirp), entry);
    return entry;
}
#endif

#if defined(__GLIBC__)
/*
 * On 32-bit glibc with large-file support, readdir is redirected to the
 * readdir64 symbol. Defining both wrappers emits the same symbol twice.
 * The readdir64 wrapper therefore also covers readdir callers on that ABI.
 */
struct dirent64 *readdir64(DIR *dirp) {
    init_pointers();
    struct dirent64 *entry = real_readdir64 ? real_readdir64(dirp) : NULL;
    if (entry) shim_v4l2_fix_dirent64(dirfd(dirp), entry);
    return entry;
}
#endif

/* Stat interceptors */
int stat(const char *pathname, struct stat *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat) {
            int handled = 0;
            int res = g_subsystems[i]->stat(pathname, statbuf, 0, &handled);
            if (handled) return res;
        }
    }
    return real_stat ? real_stat(pathname, statbuf) : -1;
}

/*
 * 32-bit Android's Bionic redirects the large-file stat interfaces to the
 * regular stat symbols. Defining both wrappers therefore creates duplicate
 * symbol definitions. Calls through stat64/lstat64/fstat64/fstatat64 resolve
 * to the regular wrappers on this ABI.
 */
#if defined(__LP64__)
int stat64(const char *pathname, struct stat64 *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat64) {
            int handled = 0;
            int res = g_subsystems[i]->stat64(pathname, statbuf, 0, &handled);
            if (handled) return res;
        }
    }
    return real_stat64 ? real_stat64(pathname, statbuf) : -1;
}
#endif

int lstat(const char *pathname, struct stat *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat) {
            int handled = 0;
            int res = g_subsystems[i]->stat(pathname, statbuf, 1, &handled);
            if (handled) return res;
        }
    }
    return real_lstat ? real_lstat(pathname, statbuf) : -1;
}

#if defined(__LP64__)
int lstat64(const char *pathname, struct stat64 *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat64) {
            int handled = 0;
            int res = g_subsystems[i]->stat64(pathname, statbuf, 1, &handled);
            if (handled) return res;
        }
    }
    return real_lstat64 ? real_lstat64(pathname, statbuf) : -1;
}
#endif

int fstat(int fd, struct stat *statbuf) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int minor = h->minor;
        const ShimSubsystemOps *ops = h->ops;
        shim_put_handle(h);
        if (ops && ops->fstat) {
            return ops->fstat(minor, statbuf);
        }
    }
    return real_fstat ? real_fstat(fd, statbuf) : -1;
}

#if defined(__LP64__)
int fstat64(int fd, struct stat64 *statbuf) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int minor = h->minor;
        const ShimSubsystemOps *ops = h->ops;
        shim_put_handle(h);
        if (ops && ops->fstat64) {
            return ops->fstat64(minor, statbuf);
        }
    }
    return real_fstat64 ? real_fstat64(fd, statbuf) : -1;
}
#endif

int fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->fstatat) {
            int handled = 0;
            int res = g_subsystems[i]->fstatat(dirfd, pathname, statbuf, flags, &handled);
            if (handled) return res;
        }
    }
    return real_fstatat ? real_fstatat(dirfd, pathname, statbuf, flags) : -1;
}

#if defined(__LP64__)
int fstatat64(int dirfd, const char *pathname, struct stat64 *statbuf, int flags) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->fstatat64) {
            int handled = 0;
            int res = g_subsystems[i]->fstatat64(dirfd, pathname, statbuf, flags, &handled);
            if (handled) return res;
        }
    }
    return real_fstatat64 ? real_fstatat64(dirfd, pathname, statbuf, flags) : -1;
}
#endif

int access(const char *pathname, int mode) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->access) {
            int handled = 0;
            int res = g_subsystems[i]->access(pathname, mode, &handled);
            if (handled) return res;
        }
    }
    return real_access ? real_access(pathname, mode) : -1;
}

/* Open interceptors */
int open(const char *pathname, int flags, ...) {
    init_pointers();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->open) {
            int handled = 0;
            int vfd = g_subsystems[i]->open(pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_open ? real_open(pathname, flags, mode) : -1;
}

#if defined(__LP64__)
int open64(const char *pathname, int flags, ...) {
    init_pointers();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->open64) {
            int handled = 0;
            int vfd = g_subsystems[i]->open64(pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_open64 ? real_open64(pathname, flags, mode) : -1;
}
#endif

/*
 * Shared non-variadic openat dispatcher. Fortified Bionic entry points must
 * call this directly: calling the public openat() symbol from inside the
 * preload DSO can be rebound by the Android linker to libc and skip the
 * subsystem hooks.
 */
int shim_intercept_openat(int dirfd, const char *pathname, int flags, mode_t mode) {
    if (pathname && strncmp(pathname, "/dev/video", 10) == 0) {
        fprintf(stderr, "[vSouchi/openat-dispatch] pid=%d dirfd=%d path=%s flags=0x%x\n",
                getpid(), dirfd, pathname, flags);
    }
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->openat) {
            int handled = 0;
            int vfd = g_subsystems[i]->openat(dirfd, pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_openat ? real_openat(dirfd, pathname, flags, mode) : -1;
}

int openat(int dirfd, const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    return shim_intercept_openat(dirfd, pathname, flags, mode);
}

/*
 * Android Bionic's internal __openat entry point is used by some NDK-linked
 * binaries (including Chromium) instead of the public openat symbol. Export
 * the same entry point from the preload library so those calls pass through
 * the virtual-device dispatcher rather than reaching the kernel directly.
 *
 * Bionic's internal ABI is non-variadic and carries mode_t as its fourth
 * argument, matching the kernel openat interface.
 */
#if defined(__ANDROID__)
/*
 * dlsym() may itself open files while init_pointers() is resolving symbols.
 * During that narrow window, do not enter the shim dispatcher: it would
 * re-enter initialization. Issue the ARM/AArch64 openat syscall directly.
 */
static int shim_bootstrap_openat(int dirfd, const char *pathname, int flags, mode_t mode) {
    long result = -ENOSYS;
#if defined(__aarch64__)
    register long x8 __asm__("x8") = __NR_openat;
    register long x0 __asm__("x0") = dirfd;
    register long x1 __asm__("x1") = (long)pathname;
    register long x2 __asm__("x2") = flags;
    register long x3 __asm__("x3") = mode;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc");
    result = x0;
#elif defined(__arm__)
    long nr = __NR_openat;
    long r0 = dirfd;
    long r1 = (long)pathname;
    long r2 = flags;
    long r3 = mode;
    /*
     * Clang reserves r7 as the frame pointer on ARM32 and rejects a
     * register variable bound to it. Save/restore it explicitly instead.
     */
    __asm__ volatile(
        "push {r7}\n"
        "mov r7, %4\n"
        "svc 0\n"
        "pop {r7}"
        : "+r"(r0)
        : "r"(r1), "r"(r2), "r"(r3), "r"(nr)
        : "memory", "cc");
    result = r0;
#else
    errno = ENOSYS;
    return -1;
#endif
    if (result < 0 && result >= -4095) {
        errno = (int)-result;
        return -1;
    }
    return (int)result;
}

__attribute__((visibility("default")))
int __openat(int dirfd, const char *pathname, int flags, mode_t mode) {
#if defined(__ANDROID__)
    if (g_init_pointers_active) {
        return shim_bootstrap_openat(dirfd, pathname, flags, mode);
    }
#endif
    return shim_intercept_openat(dirfd, pathname, flags, mode);
}
#endif

#if defined(__LP64__)
int openat64(int dirfd, const char *pathname, int flags, ...) {
    init_pointers();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->openat64) {
            int handled = 0;
            int vfd = g_subsystems[i]->openat64(dirfd, pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_openat64 ? real_openat64(dirfd, pathname, flags, mode) : -1;
}
#endif

/* Sysfs topology and standard I/O interceptors */
ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->readlink) {
            int handled = 0;
            ssize_t res = g_subsystems[i]->readlink(pathname, buf, bufsiz, &handled);
            if (handled) return res;
        }
    }
    return real_readlink ? real_readlink(pathname, buf, bufsiz) : -1;
}

ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    (void)dirfd;
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->readlink) {
            int handled = 0;
            ssize_t res = g_subsystems[i]->readlink(pathname, buf, bufsiz, &handled);
            if (handled) return res;
        }
    }
    return real_readlinkat ? real_readlinkat(dirfd, pathname, buf, bufsiz) : -1;
}

FILE *fopen(const char *pathname, const char *mode) {
    init_pointers();
    if (!shim_any_subsystem_is_path(pathname)) return real_fopen ? real_fopen(pathname, mode) : NULL;
    int fd = open(pathname, 0);
    if (fd >= 0) return fdopen(fd, mode);
    return real_fopen ? real_fopen(pathname, mode) : NULL;
}

#if defined(__LP64__)
FILE *fopen64(const char *pathname, const char *mode) {
    init_pointers();
    if (!shim_any_subsystem_is_path(pathname)) return real_fopen64 ? real_fopen64(pathname, mode) : NULL;
    int fd = open64(pathname, 0);
    if (fd >= 0) return fdopen(fd, mode);
    return real_fopen64 ? real_fopen64(pathname, mode) : NULL;
}
#endif

int close(int fd) {
    init_pointers();
    int saved_errno = errno;

    ShimHandle *h = NULL;
    if (fd >= 0 && fd < MAX_SHIM_FDS) {
        pthread_mutex_lock(&g_handles_mutex);
        h = g_vsouchi_handles[fd];
        if (h) {
            g_vsouchi_handles[fd] = NULL;
            g_vsouchi_fds[fd] = 0;
            g_vsouchi_fd_flags[fd] = 0;
        }
        pthread_mutex_unlock(&g_handles_mutex);

        if (h && h->ops && h->ops->event_cleanup) {
            h->ops->event_cleanup(fd);
        }
    }

    int ret = real_close ? real_close(fd) : -1;

    if (h) {
        shim_put_handle(h);
    }

    if (ret == 0) {
        errno = saved_errno;
    }
    return ret;
}

static void track_dup_fd(int oldfd, int newfd, int cloexec) {
    if (newfd < 0 || newfd >= MAX_SHIM_FDS) return;
    pthread_mutex_lock(&g_handles_mutex);
    ShimHandle *h = (oldfd >= 0 && oldfd < MAX_SHIM_FDS) ? g_vsouchi_handles[oldfd] : NULL;
    if (h) {
        h->refcount++;
        g_vsouchi_handles[newfd] = h;
        g_vsouchi_fds[newfd] = 1;
        g_vsouchi_fd_flags[newfd] = cloexec
            ? (g_vsouchi_fd_flags[oldfd] | O_CLOEXEC)
            : (g_vsouchi_fd_flags[oldfd] & ~O_CLOEXEC);
    }
    pthread_mutex_unlock(&g_handles_mutex);
}

int dup(int oldfd) {
    init_pointers();
    int newfd = real_dup ? real_dup(oldfd) : -1;
    if (newfd >= 0 && oldfd != newfd) track_dup_fd(oldfd, newfd, 0);
    return newfd;
}

int dup2(int oldfd, int newfd) {
    init_pointers();
    if (oldfd == newfd) return real_dup2 ? real_dup2(oldfd, newfd) : -1;
    if (newfd >= 0 && newfd < MAX_SHIM_FDS && g_vsouchi_fds[newfd]) close(newfd);
    int res = real_dup2 ? real_dup2(oldfd, newfd) : -1;
    if (res >= 0) track_dup_fd(oldfd, res, 0);
    return res;
}

/*
 * Replace the kernel object behind a virtual V4L2 descriptor while retaining
 * its shim identity. REQBUFS installs an eventfd at the same numeric fd; the
 * descriptor must continue routing ioctls through the original ShimHandle.
 */
int shim_adopt_eventfd(int fd, int event_fd, ShimHandle *h) {
    if (fd < 0 || fd >= MAX_SHIM_FDS || event_fd < 0 || !h) {
        errno = EBADF;
        return -1;
    }
    if (!real_dup2 || real_dup2(event_fd, fd) < 0) return -1;

    ShimHandle *replaced = NULL;
    pthread_mutex_lock(&g_handles_mutex);
    if (g_vsouchi_handles[fd] != h) {
        replaced = g_vsouchi_handles[fd];
        h->refcount++;
        g_vsouchi_handles[fd] = h;
        g_vsouchi_fds[fd] = 1;
    }
    pthread_mutex_unlock(&g_handles_mutex);

    if (replaced) shim_put_handle(replaced);
    return 0;
}

int dup3(int oldfd, int newfd, int flags) {
    init_pointers();
    if (oldfd == newfd) { errno = EINVAL; return -1; }
    if (newfd >= 0 && newfd < MAX_SHIM_FDS && g_vsouchi_fds[newfd]) close(newfd);
    int res = real_dup3 ? real_dup3(oldfd, newfd, flags) : -1;
    if (res >= 0) track_dup_fd(oldfd, res, (flags & O_CLOEXEC) != 0);
    return res;
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int index = (int)(offset / 0x1000000);
        void *res = MAP_FAILED;
        pthread_mutex_lock(&h->lock);
        if (index >= 0 && index < MAX_SHIM_MEMFDS && h->memfds[index] >= 0) {
            res = real_mmap ? real_mmap(addr, length, prot, flags, h->memfds[index], 0) : MAP_FAILED;
        }
        pthread_mutex_unlock(&h->lock);
        shim_put_handle(h);
        if (res != MAP_FAILED) return res;
    }
    return real_mmap ? real_mmap(addr, length, prot, flags, fd, offset) : MAP_FAILED;
}

/*
 * 32-bit Android/Bionic callers use mmap64 before issuing mmap2, so this
 * wrapper must be present there. On 32-bit glibc with large-file support,
 * sys/mman.h redirects the mmap definition to the mmap64 symbol; defining
 * a second mmap64 wrapper would emit a duplicate symbol.
 */
#if defined(__LP64__) || defined(__ANDROID__)
void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int index = (int)(offset / 0x1000000);
        void *res = MAP_FAILED;
        pthread_mutex_lock(&h->lock);
        if (index >= 0 && index < MAX_SHIM_MEMFDS && h->memfds[index] >= 0) {
            if (real_mmap64) res = real_mmap64(addr, length, prot, flags, h->memfds[index], 0);
            else res = real_mmap ? real_mmap(addr, length, prot, flags, h->memfds[index], 0) : MAP_FAILED;
        }
        pthread_mutex_unlock(&h->lock);
        shim_put_handle(h);
        if (res != MAP_FAILED) return res;
    }
    if (real_mmap64) return real_mmap64(addr, length, prot, flags, fd, offset);
    return real_mmap ? real_mmap(addr, length, prot, flags, fd, (off_t)offset) : MAP_FAILED;
}
#endif

int ioctl(int fd, ioctl_req_t request, ...) {
    init_pointers();
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);

    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        const ShimSubsystemOps *ops = h->ops;
        const char *subsystem = (ops && ops->name) ? ops->name : "(unnamed)";
        shim_put_handle(h);
        if (ops && ops->handle_ioctl) {
            int result = ops->handle_ioctl(fd, (int)request, arg);
            if (result < 0) {
                fprintf(stderr, "[vSouchi/ioctl] handled fd=%d request=0x%08x subsystem=%s result=%d errno=%d\\n",
                        fd, (uint32_t)request, subsystem, result, errno);
            }
            return result;
        }
        fprintf(stderr, "[vSouchi/ioctl] tracked fd=%d request=0x%08x but no handler\\n",
                fd, (uint32_t)request);
        errno = ENOTTY;
        return -1;
    }

    fprintf(stderr, "[vSouchi/ioctl] UNTRACKED fd=%d request=0x%08x; forwarding to kernel\\n",
            fd, (uint32_t)request);
    return real_ioctl ? real_ioctl(fd, request, arg) : -1;
}

long syscall(long number, ...) {
    if (number == SYS_openat) {
        /* Log at the exported libc syscall() boundary, before subsystem dispatch. */
        va_list trace_args;
        va_start(trace_args, number);
        long trace_dirfd = va_arg(trace_args, long);
        const char *trace_path = (const char *)va_arg(trace_args, long);
        if (trace_path && strncmp(trace_path, "/dev/video", 10) == 0) {
            fprintf(stderr, "[vSouchi/io-syscall] exported wrapper pid=%d dirfd=%ld path=%s\\n",
                    getpid(), trace_dirfd, trace_path);
        }
        va_end(trace_args);
    }
    init_pointers();

    va_list args;
    va_start(args, number);
    long a1 = va_arg(args, long);
    long a2 = va_arg(args, long);
    long a3 = va_arg(args, long);
    long a4 = va_arg(args, long);
    long a5 = va_arg(args, long);
    long a6 = va_arg(args, long);
    va_end(args);

#ifdef SYS_openat
    /* Chromium may call openat through the exported syscall() API instead
     * of the openat()/__openat_2 libc entry points. Route that path through
     * the same virtual-device dispatcher before forwarding to the kernel.
     */
    if (number == SYS_openat) {
        return (long)shim_intercept_openat(
            (int)a1, (const char *)a2, (int)a3, (mode_t)a4);
    }
#endif

#ifdef SYS_getdents64
    if (number == SYS_getdents64) {
        /* Raw getdents64 callers bypass the readdir()/readdir64() wrappers.
         * Rewrite active vSouchi video socket entries before callers inspect
         * d_type and discard non-character devices.
         */
        long count = real_syscall
            ? real_syscall(number, a1, a2, a3, a4, a5, a6) : -1;
        if (count > 0) {
            char *cursor = (char *)a2;
            long remaining = count;
            const size_t header_size = offsetof(struct shim_linux_dirent64, d_name);
            while (remaining >= (long)(header_size + 1)) {
                struct shim_linux_dirent64 *entry =
                    (struct shim_linux_dirent64 *)cursor;
                if (entry->d_reclen < header_size + 1 ||
                    (long)entry->d_reclen > remaining) {
                    break;
                }
                shim_v4l2_fix_dirent_name((int)a1, entry->d_name, &entry->d_type);
                cursor += entry->d_reclen;
                remaining -= entry->d_reclen;
            }
        }
        return count;
    }
#endif
    if (number == SYS_ioctl) {
        int fd = (int)a1;
        if (fd >= 0 && fd < 1024 && g_vsouchi_fds[fd]) {
            return ioctl(fd, (ioctl_req_t)a2, (void *)a3);
        }
    }
#ifdef SYS_mmap
    else if (number == SYS_mmap) {
        int fd = (int)a5;
        if (fd >= 0 && fd < 1024 && g_vsouchi_fds[fd]) {
            return (long)mmap((void *)a1, (size_t)a2, (int)a3, (int)a4, fd, (off_t)a6);
        }
    }
#endif
#ifdef SYS_mmap2
    /*
     * ARM EABI exposes mmap2 instead of mmap. Its final argument is an
     * offset in 4096-byte pages, not bytes.
     */
    else if (number == SYS_mmap2) {
        int fd = (int)a5;
        if (fd >= 0 && fd < 1024 && g_vsouchi_fds[fd]) {
            /*
             * Route mmap2 through the shim's mmap() interceptor. Calling
             * libc mmap64() here bypasses our V4L2 memfd translation on
             * 32-bit Android, causing the eventfd-backed virtual fd to be
             * passed to the kernel and mmap2() to fail with ENODEV.
             *
             * V4L2 buffer offsets are small (slot-based offsets), so the
             * byte offset fits the 32-bit off_t used by this ABI.
             */
            return (long)mmap((void *)a1, (size_t)a2, (int)a3, (int)a4,
                              fd, (off_t)((off64_t)a6 * 4096));
        }
    }
#endif
#ifdef SYS_open
    else if (number == SYS_open) {
        for (int i = 0; i < g_subsystem_count; i++) {
            if (g_subsystems[i]->open) {
                int handled = 0;
                int vfd = g_subsystems[i]->open((const char *)a1, (int)a2, (mode_t)a3, &handled);
                if (handled) return (long)vfd;
            }
        }
    }
#endif
    else if (number == SYS_openat) {
        for (int i = 0; i < g_subsystem_count; i++) {
            if (g_subsystems[i]->syscall_openat) {
                int handled = 0;
                long vfd = g_subsystems[i]->syscall_openat(a1, (const char *)a2, a3, a4, &handled);
                if (handled) return vfd;
            }
        }
    }
#ifdef SYS_close
    else if (number == SYS_close) {
        return (long)close((int)a1);
    }
#endif
#ifdef SYS_readlinkat
    else if (number == SYS_readlinkat) {
        for (int i = 0; i < g_subsystem_count; i++) {
            if (g_subsystems[i]->readlink) {
                int handled = 0;
                ssize_t res = g_subsystems[i]->readlink((const char *)a2, (char *)a3, (size_t)a4, &handled);
                if (handled) return (long)res;
            }
        }
    }
#endif
#ifdef SYS_dup
    else if (number == SYS_dup) {
        return (long)dup((int)a1);
    }
#endif
#ifdef SYS_dup2
    else if (number == SYS_dup2) {
        return (long)dup2((int)a1, (int)a2);
    }
#endif
#ifdef SYS_dup3
    else if (number == SYS_dup3) {
        return (long)dup3((int)a1, (int)a2, (int)a3);
    }
#endif

    return real_syscall ? real_syscall(number, a1, a2, a3, a4, a5, a6) : -1;
}
