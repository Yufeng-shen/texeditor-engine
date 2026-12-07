/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * texeditor_platform.h — Platform abstraction helpers for POSIX, Win32, and WebAssembly.
 */

#ifndef TEXEDITOR_PLATFORM_H
#define TEXEDITOR_PLATFORM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#if defined(__EMSCRIPTEN__)
#  define TEXEDITOR_OS_WASM  1
#  define TEXEDITOR_OS_WIN32 0
#  define TEXEDITOR_OS_POSIX 0
#elif defined(_WIN32)
#  define TEXEDITOR_OS_WASM  0
#  define TEXEDITOR_OS_WIN32 1
#  define TEXEDITOR_OS_POSIX 0
#else
#  define TEXEDITOR_OS_WASM  0
#  define TEXEDITOR_OS_WIN32 0
#  define TEXEDITOR_OS_POSIX 1
#endif

#if TEXEDITOR_OS_WASM
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
#  include <emscripten/emscripten.h>
#  ifdef __wasm_simd128__
#    include <wasm_simd128.h>
#  endif
#elif TEXEDITOR_OS_WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOGDI
#    define NOGDI
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  define boolean texeditor_win32_boolean_guard
#  include <windows.h>
#  undef boolean
#  undef small
#  undef min
#  undef max
#  undef interface
#  undef near
#  undef far
#  include <io.h>
#  include <process.h>
#  include <direct.h>
#else
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
#  include <time.h>
#endif

/* High-resolution monotonic clock in nanoseconds */
static inline uint64_t texeditor_monotonic_ns(void)
{
#if TEXEDITOR_OS_WASM
    return (uint64_t)(emscripten_get_now() * 1000000.0);
#elif TEXEDITOR_OS_WIN32
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER now;
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    QueryPerformanceCounter(&now);
    if (freq.QuadPart <= 0) {
        return (uint64_t)GetTickCount64() * 1000000ULL;
    }
    /* Scale carefully to avoid 64-bit overflow */
    uint64_t sec = (uint64_t)(now.QuadPart / freq.QuadPart);
    uint64_t rem = (uint64_t)(now.QuadPart % freq.QuadPart);
    return sec * 1000000000ULL + (rem * 1000000000ULL) / (uint64_t)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static inline int texeditor_getpid(void)
{
#if TEXEDITOR_OS_WIN32
    return (int)_getpid();
#else
    return (int)getpid();
#endif
}

static inline int texeditor_unlink(const char *path)
{
    if (path == NULL || path[0] == '\0') return -1;
#if TEXEDITOR_OS_WIN32
    return _unlink(path);
#else
    return unlink(path);
#endif
}

static inline int texeditor_setenv(const char *name, const char *val)
{
    if (name == NULL || val == NULL) return -1;
#if TEXEDITOR_OS_WIN32
    return _putenv_s(name, val);
#else
    return setenv(name, val, 1);
#endif
}

static inline int texeditor_is_abs_path(const char *p)
{
    if (p == NULL || p[0] == '\0') return 0;
    if (p[0] == '/' || p[0] == '\\') return 1;
    if (isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '/' || p[2] == '\\')) {
        return 1;
    }
    return 0;
}

static inline void texeditor_get_temp_dir(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) return;
#if TEXEDITOR_OS_WIN32
    const char *td = getenv("TEMP");
    if (!td || !td[0]) td = getenv("TMP");
    if (!td || !td[0]) td = ".";
#else
    const char *td = getenv("TMPDIR");
    if (!td || !td[0]) td = "/tmp";
#endif
    snprintf(buf, cap, "%s", td);
    size_t len = strlen(buf);
    while (len > 1 && (buf[len - 1] == '/' || buf[len - 1] == '\\')) {
        buf[--len] = '\0';
    }
}

static inline int texeditor_atomic_write_file(const char *path, const uint8_t *data, size_t len)
{
    if (path == NULL || path[0] == '\0') return -1;
    char tmp_path[1088];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", path, texeditor_getpid());
#if TEXEDITOR_OS_WIN32
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) return -1;
    if (len > 0 && data != NULL && fwrite(data, 1, len, fp) != len) {
        fclose(fp);
        _unlink(tmp_path);
        return -1;
    }
    fclose(fp);
    if (!MoveFileExA(tmp_path, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        _unlink(tmp_path);
        return -1;
    }
    return 0;
#elif TEXEDITOR_OS_WASM
    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) return -1;
    if (len > 0 && data != NULL && fwrite(data, 1, len, fp) != len) {
        fclose(fp);
        unlink(tmp_path);
        return -1;
    }
    fclose(fp);
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
#else
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, data + written, len - written);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            unlink(tmp_path);
            return -1;
        }
        written += (size_t)n;
    }
    close(fd);
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
#endif
}

#endif /* TEXEDITOR_PLATFORM_H */
