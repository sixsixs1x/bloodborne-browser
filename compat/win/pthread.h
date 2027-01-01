#pragma once
#include <stddef.h>
typedef struct { void *lock; } pthread_mutex_t;
typedef void *pthread_t;
#define PTHREAD_MUTEX_INITIALIZER {0}
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_unlock(pthread_mutex_t *m);
int pthread_create(pthread_t *thread, const void *attr, void *(*start)(void *), void *arg);
int pthread_detach(pthread_t thread);
pthread_t pthread_self(void);
int pthread_getname_np(pthread_t thread, char *name, size_t size);
