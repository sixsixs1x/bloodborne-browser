#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

__attribute__((constructor)) static void binary_files(void) { _set_fmode(_O_BINARY); }

static DWORD protection(int prot) {
    if (prot & 4) return prot & 2 ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    return prot & 2 ? PAGE_READWRITE : prot & 1 ? PAGE_READONLY : PAGE_NOACCESS;
}
void *mmap(void *address, size_t size, int prot, int flags, int fd, int64_t offset) {
    (void)offset;
    if (fd != -1) return (void *)-1;
    void *p = VirtualAlloc(address, size, MEM_RESERVE | MEM_COMMIT, protection(prot));
    if (!p) return (void *)-1;
    if ((flags & 0x10) && p != address) { VirtualFree(p, 0, MEM_RELEASE); return (void *)-1; }
    return p;
}
int munmap(void *address, size_t size) { (void)size; return VirtualFree(address, 0, MEM_RELEASE) ? 0 : -1; }
int mprotect(void *address, size_t size, int prot) {
    DWORD old;
    return VirtualProtect(address, size, protection(prot), &old) ? 0 : -1;
}
int ftruncate(int fd, int64_t size) { return _chsize_s(fd, size); }
unsigned sleep(unsigned seconds) { Sleep(seconds * 1000); return 0; }
int usleep(unsigned microseconds) { Sleep((microseconds + 999) / 1000); return 0; }
long sysconf(int name) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return name == 1 ? (long)info.dwPageSize : (long)info.dwNumberOfProcessors;
}
int clock_gettime(int clock, struct timespec *t) {
    (void)clock;
    LARGE_INTEGER hz, now;
    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&now);
    t->tv_sec = now.QuadPart / hz.QuadPart;
    t->tv_nsec = (long)((now.QuadPart % hz.QuadPart) * 1000000000 / hz.QuadPart);
    return 0;
}

typedef struct { void *lock; } mutex;
int pthread_mutex_lock(mutex *m) { AcquireSRWLockExclusive((SRWLOCK *)m); return 0; }
int pthread_mutex_unlock(mutex *m) { ReleaseSRWLockExclusive((SRWLOCK *)m); return 0; }
typedef struct { void *(*start)(void *); void *arg; } start_info;
static DWORD WINAPI thread_main(void *p) {
    start_info info = *(start_info *)p;
    free(p);
    info.start(info.arg);
    return 0;
}
int pthread_create(void **thread, const void *attr, void *(*start)(void *), void *arg) {
    (void)attr;
    start_info *info = malloc(sizeof(*info));
    if (!info) return 1;
    *info = (start_info){start, arg};
    *thread = CreateThread(NULL, 0, thread_main, info, 0, NULL);
    if (!*thread) { free(info); return 1; }
    return 0;
}
int pthread_detach(void *thread) { return CloseHandle(thread) ? 0 : 1; }
void *pthread_self(void) { return GetCurrentThread(); }
int pthread_getname_np(void *thread, char *name, size_t size) { (void)thread; if (size) name[0] = 0; return 0; }

void *dlopen(const char *path, int mode) { (void)mode; return LoadLibraryA(path); }
void *dlsym(void *library, const char *name) { return (void *)GetProcAddress(library, name); }
const char *dlerror(void) {
    static char text[64];
    snprintf(text, sizeof(text), "Windows error %lu", GetLastError());
    return text;
}

void *memmem(const void *hay, size_t n, const void *needle, size_t m) {
    const char *h = hay;
    for (size_t i = 0; m && i + m <= n; ++i)
        if (!memcmp(h + i, needle, m)) return (void *)(h + i);
    return NULL;
}

typedef unsigned __int128 u128;
typedef __int128 i128;
static u128 divide(u128 a, u128 b, u128 *rest) {
    u128 q = 0, r = 0;
    for (int i = 127; i >= 0; --i) {
        r = r << 1 | (a >> i & 1);
        if (r >= b) { r -= b; q |= (u128)1 << i; }
    }
    if (rest) *rest = r;
    return q;
}
u128 __udivti3(u128 a, u128 b) { return divide(a, b, NULL); }
u128 __umodti3(u128 a, u128 b) { u128 r; divide(a, b, &r); return r; }
i128 __divti3(i128 a, i128 b) { const u128 q = divide(a < 0 ? -(u128)a : (u128)a, b < 0 ? -(u128)b : (u128)b, NULL); return (a < 0) != (b < 0) ? -(i128)q : (i128)q; }
i128 __modti3(i128 a, i128 b) { u128 r; divide(a < 0 ? -(u128)a : (u128)a, b < 0 ? -(u128)b : (u128)b, &r); return a < 0 ? -(i128)r : (i128)r; }
int setenv(const char *name, const char *value, int overwrite) { return !overwrite && getenv(name) ? 0 : _putenv_s(name, value); }
