#pragma once
#include <io.h>
#include <process.h>
#include <stdint.h>
#include <string.h>
#ifndef CINNABAR_SSIZE_T
#define CINNABAR_SSIZE_T
typedef int64_t ssize_t;
#endif
int ftruncate(int fd, int64_t size);
unsigned sleep(unsigned seconds);
int usleep(unsigned microseconds);
long sysconf(int name);
enum { _SC_PAGESIZE = 1, _SC_NPROCESSORS_ONLN = 2 };
