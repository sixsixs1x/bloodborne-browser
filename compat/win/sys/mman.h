#pragma once
#include <stddef.h>
#include <stdint.h>
enum { PROT_NONE = 0, PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4 };
enum { MAP_PRIVATE = 2, MAP_FIXED = 0x10, MAP_ANON = 0x20, MAP_ANONYMOUS = 0x20 };
#define MAP_FAILED ((void *)-1)
void *mmap(void *address, size_t size, int prot, int flags, int fd, int64_t offset);
int munmap(void *address, size_t size);
int mprotect(void *address, size_t size, int prot);
