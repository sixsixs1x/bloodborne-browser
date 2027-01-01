#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>
#include <emscripten.h>
#include <emscripten/stack.h>
#include "common/types.h"
#include "core/cinnabar/stacks.h"
#include "core/interpreter/cpu.h"

namespace Core::Stacks {
namespace {
constexpr u64 Size = 512 << 10, Pattern = 0x5C5C5C5C5C5C5C5CULL;
using Clock = std::chrono::steady_clock;
std::mutex mutex;
std::vector<VAddr> ends;

struct Ended {
    pthread_t thread;
    Interpreter::Cpu* cpu;
    Clock::time_point since;
};
std::vector<Ended> ended;

struct Watched {
    VAddr end = emscripten_stack_get_end();
    Watched() {
        std::memset(reinterpret_cast<void*>(end), static_cast<int>(Pattern & 0xFF), emscripten_stack_get_current() - end - 1024);
        std::scoped_lock lock{mutex};
        ends.push_back(end);
    }
    ~Watched() {
        std::scoped_lock lock{mutex};
        std::erase(ends, end);
        ended.push_back({pthread_self(), Interpreter::Cpu::CurrentIfAny(), Clock::now()});
    }
};

struct Start {
    void* (*func)(void*);
    void* arg;
};

void Collect() {
    std::scoped_lock lock{mutex};
    std::erase_if(ended, [now = Clock::now()](const Ended& e) {
        if (now - e.since < std::chrono::seconds{1} || pthread_tryjoin_np(e.thread, nullptr) == EBUSY) {
            return false;
        }
        delete e.cpu;
        return true;
    });
}

void* Run(void* p) {
    const Start start = *static_cast<Start*>(p);
    delete static_cast<Start*>(p);
    thread_local Watched watched;
    (void)&watched;
    return start.func(start.arg);
}
}

int Create(pthread_t* thread, void* (*func)(void*), void* arg) {
    Collect();
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, Size);
    auto* start = new Start{func, arg};
    const int result = pthread_create(thread, &attr, Run, start);
    if (result != 0) {
        delete start;
    }
    pthread_attr_destroy(&attr);
    return result;
}

extern "C" EMSCRIPTEN_KEEPALIVE double cinnabar_stack_left() {
    u64 least = Size;
    std::scoped_lock lock{mutex};
    for (const VAddr end : ends) {
        u64 left = 0;
        while (left < least && *reinterpret_cast<const volatile u64*>(end + left) == Pattern) {
            left += 64;
        }
        least = std::min(least, left);
    }
    return static_cast<double>(least);
}
}
