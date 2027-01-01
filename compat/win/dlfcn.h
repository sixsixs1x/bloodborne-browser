#pragma once
enum { RTLD_NOW = 2, RTLD_LOCAL = 4 };
void *dlopen(const char *path, int mode);
void *dlsym(void *library, const char *name);
const char *dlerror(void);
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
static inline int dladdr(const void *address, Dl_info *info) { (void)address; (void)info; return 0; }
