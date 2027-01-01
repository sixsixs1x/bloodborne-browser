#pragma once

#include <pthread.h>

namespace Core::Stacks {
int Create(pthread_t* thread, void* (*func)(void*), void* arg);
}
