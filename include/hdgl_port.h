/*
 * hdgl_port.h  -  the few file calls the store makes, on POSIX and on Windows
 *
 * POSIX (Linux ELF, macOS, BSD): the system's own pread / pwrite / ftruncate.
 * Windows (.exe / .dll, built with MinGW-w64): the same calls made from the
 * Win32 file API, files opened in binary mode. Nothing else differs: the store
 * writes byte-for-byte the same strand files and signs on both.
 */
#ifndef HDGL_PORT_H
#define HDGL_PORT_H

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <string.h>

#if defined(_WIN32)
# include <windows.h>
# include <io.h>
# include <direct.h>
# include <errno.h>
# define HDGL_O_BINARY O_BINARY

static inline long long hdgl_pwrite_(int fd, const void *buf, size_t n, long long off) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    OVERLAPPED o; memset(&o, 0, sizeof o);
    o.Offset = (DWORD)(off & 0xFFFFFFFFu); o.OffsetHigh = (DWORD)((unsigned long long)off >> 32);
    DWORD w = 0;
    if (h == INVALID_HANDLE_VALUE || !WriteFile(h, buf, (DWORD)n, &w, &o)) { errno = EIO; return -1; }
    return (long long)w;
}
static inline long long hdgl_pread_(int fd, void *buf, size_t n, long long off) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    OVERLAPPED o; memset(&o, 0, sizeof o);
    o.Offset = (DWORD)(off & 0xFFFFFFFFu); o.OffsetHigh = (DWORD)((unsigned long long)off >> 32);
    DWORD r = 0;
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!ReadFile(h, buf, (DWORD)n, &r, &o)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return (long long)r;
}
static inline int hdgl_ftruncate_(int fd, long long len) { return _chsize_s(fd, len) == 0 ? 0 : -1; }
static inline int hdgl_mkdir_(const char *p, int mode) { (void)mode; return _mkdir(p); }

# define pwrite(fd, b, n, off)  hdgl_pwrite_((fd), (b), (n), (long long)(off))
# define pread(fd, b, n, off)   hdgl_pread_((fd), (b), (n), (long long)(off))
# define ftruncate(fd, len)     hdgl_ftruncate_((fd), (long long)(len))
# define mkdir(p, mode)         hdgl_mkdir_((p), (mode))
# define fsync(fd)              _commit(fd)
/* rename over an existing file (MoveFileEx: rename() refuses on Windows) */
static inline int hdgl_replace_file(const char *from, const char *to) {
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}

/* clock_gettime without the pthread library: wall clock and a steady clock */
# include <time.h>
static inline int hdgl_clock_gettime_(int clk, struct timespec *ts) {
    if (clk == CLOCK_REALTIME) {
        FILETIME ft; GetSystemTimePreciseAsFileTime(&ft);
        unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        t -= 116444736000000000ULL;                      /* 1601 -> 1970, in 100 ns */
        ts->tv_sec = (time_t)(t / 10000000ULL); ts->tv_nsec = (long)(t % 10000000ULL) * 100;
    } else {
        LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
        ts->tv_sec = (time_t)(c.QuadPart / f.QuadPart);
        ts->tv_nsec = (long)((c.QuadPart % f.QuadPart) * 1000000000LL / f.QuadPart);
    }
    return 0;
}
# define clock_gettime(c, ts)   hdgl_clock_gettime_((c), (ts))
#else
# include <unistd.h>
# include <stdio.h>
# define HDGL_O_BINARY 0
static inline int hdgl_replace_file(const char *from, const char *to) { return rename(from, to); }
#endif

#endif /* HDGL_PORT_H */
