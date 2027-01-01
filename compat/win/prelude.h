#pragma once
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef __ASSEMBLER__
#include <stdint.h>
#include <direct.h>
#include <time.h>
#define CLOCK_MONOTONIC 1
int setenv(const char *name, const char *value, int overwrite);
int clock_gettime(int clock, struct timespec *t);
#define strdup _strdup
#include <stddef.h>
void *memmem(const void *hay, size_t n, const void *needle, size_t m);
#define strtok_r strtok_s
#define fileno _fileno
#define sigjmp_buf jmp_buf
#define sigsetjmp(env, save) setjmp(env)
#define siglongjmp longjmp
#define _longjmp longjmp
#define mkdir(path, mode) _mkdir(path)
#define SIGBUS SIGSEGV
#define SIGTRAP SIGILL
#endif
