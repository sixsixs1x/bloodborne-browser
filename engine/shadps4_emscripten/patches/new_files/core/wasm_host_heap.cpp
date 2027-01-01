// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <emscripten/console.h>
#include <mimalloc.h>
#include "core/wasm_layout.h"

using namespace Core::WasmLayout;

[[gnu::constructor(101)]] static void LargePiecesAreGivenBack() {
    mi_option_set(mi_option_arena_max_object_size, 256);
}

static std::atomic<std::uint64_t> extra_end{HostExtraMin};
static std::atomic<bool> first_part_closed{};

extern "C" std::uint64_t cinnabar_heap_extra_end() {
    return extra_end;
}

extern "C" void cinnabar_heap_close_first_part() {
    first_part_closed = true;
}

static void* FromSecondPart(std::uint64_t increment) {
    increment = (increment + 15) & ~std::uint64_t{15};
    std::uint64_t at = extra_end;
    do {
        if (at + increment > HostExtraMax || __builtin_wasm_memory_size(0) * 65536 < HostExtraMax) {
            return nullptr;
        }
    } while (!extra_end.compare_exchange_weak(at, at + increment));
    if (at == HostExtraMin) {
        emscripten_err("the emulator's heap goes on after the game's memory");
    }
    return reinterpret_cast<void*>(at);
}

extern "C" void* __real__sbrk64(std::int64_t increment);
extern "C" void* __wrap__sbrk64(std::int64_t increment) {
    constexpr std::int64_t Margin = 64 << 20;
    if (increment > 0 && (first_part_closed || reinterpret_cast<std::int64_t>(__real__sbrk64(0)) + increment + Margin >
                                                   static_cast<std::int64_t>(HostEnd))) {
        if (void* more = FromSecondPart(static_cast<std::uint64_t>(increment))) {
            return more;
        }
        emscripten_errf("the emulator's heap is full: at %zu MB, %zu MB more asked for",
                        static_cast<std::size_t>(reinterpret_cast<std::size_t>(__real__sbrk64(0)) + extra_end - HostExtraMin) >> 20,
                        static_cast<std::size_t>(increment) >> 20);
        errno = ENOMEM;
        return reinterpret_cast<void*>(-1);
    }
    return __real__sbrk64(increment);
}
