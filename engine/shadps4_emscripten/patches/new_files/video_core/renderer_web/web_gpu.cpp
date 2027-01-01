// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstddef>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <set>
#include <emscripten.h>
#include <emscripten/console.h>
#include <emscripten/threading.h>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "video_core/renderer_web/web_gpu.h"

namespace Web::Gpu {

namespace {

// Read field by field by Module.shadps4GpuSubmit in emscripten/webgpu.js. The block it points
// into (this header, the JSON, then the upload area) is freed by the page once it's done.
struct JsBatch {
    u64 json;
    u64 json_size;
    u64 upload;
    u64 upload_size;
    u64 done; // u32 status word, or 0 when nobody waits
    u64 number;
};
static_assert(sizeof(JsBatch) == 48);
struct Behind {
    u64 kb;
    void* sides;
};
std::atomic<u32> finished{0};
double waits[2 + static_cast<size_t>(Why::Count)]{};
struct CountedWait {
    const Why why;
    const double start = emscripten_get_now();
    ~CountedWait() {
        waits[0]++;
        waits[1] += emscripten_get_now() - start;
        waits[2 + static_cast<size_t>(why)]++;
    }
};

std::atomic<u32> in_flight{0};
constexpr u32 MaxInFlight = 64 * 1024;

// Blocks until the page's batch handler stores a nonzero status into `done`. There's no giving
// up: the handler writes into this thread's stack when it finishes.
u32 WaitForBatch(std::atomic<u32>& done, Why why) {
    const CountedWait counted{why};
    const double start = counted.start;
    double next_warning = 10000.0;
    u32 status;
    while ((status = done.load(std::memory_order_acquire)) == 0) {
        emscripten_futex_wait(&done, 0, 1000.0);
        if (const double elapsed = emscripten_get_now() - start; elapsed >= next_warning) {
            LOG_WARNING(Render, "WebGPU batch still running after {:.0f}s", elapsed / 1000);
            next_warning += 10000.0;
        }
    }
    return status;
}

} // namespace

u64 Finished() {
    return finished.load(std::memory_order_acquire);
}
void WaitUntilFinished(u64 batch, Why why) {
    const CountedWait counted{why};
    WaitUntilFinished(batch);
}
void WaitUntilFinished(u64 batch) {
    for (u32 now; (now = finished.load(std::memory_order_acquire)) < batch;) {
        emscripten_futex_wait(&finished, now, 1000.0);
    }
}
extern "C" EMSCRIPTEN_KEEPALIVE double* cinnabar_waits() {
    return waits;
}

void FreeSides(void* first) {
    for (auto* side = static_cast<Batch::Side*>(first); side != nullptr;) {
        std::free(std::exchange(side, side->before));
    }
}

extern "C" EMSCRIPTEN_KEEPALIVE void shadps4_gpu_release(void* block) {
    finished.store(static_cast<u32>(static_cast<const JsBatch*>(block)->number), std::memory_order_release);
    emscripten_futex_wake(&finished, INT_MAX);
    const auto [kb, sides] = *reinterpret_cast<const Behind*>(static_cast<u8*>(block) + sizeof(JsBatch));
    FreeSides(sides);
    std::free(block);
    in_flight -= static_cast<u32>(kb);
    emscripten_futex_wake(&in_flight, INT_MAX);
}

extern "C" EMSCRIPTEN_KEEPALIVE void cinnabar_free(void* text) {
    std::free(text);
}
void Build(const Json& command) {
    const std::string text = command.dump(-1, ' ', false, Json::error_handler_t::replace);
    void* copy = std::malloc(text.size());
    ASSERT_MSG(copy != nullptr, "no memory for {} KB of shader text", text.size() >> 10);
    std::memcpy(copy, text.data(), text.size());
    MAIN_THREAD_ASYNC_EM_ASM({ Module["shadps4GpuBuild"](Number($0), Number($1)); }, copy, text.size());
}

void LogOnce(bool error, const std::string& message) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::scoped_lock lk{mutex};
    if (!seen.insert(message).second) {
        return;
    }
    if (error) {
        LOG_ERROR(Render, "{}", message);
    } else {
        LOG_WARNING(Render, "{}", message);
    }
}

bool Available() {
    static const bool available = MAIN_THREAD_EM_ASM_INT({
        var gpu = Module["shadps4Gpu"];
        return gpu && gpu.device && Module["shadps4GpuSubmit"] ? 1 : 0;
    }) != 0;
    return available;
}

const Features& GetFeatures() {
    static const Features features = [] {
        Features f{};
        if (!Available()) {
            return f;
        }
        u32 words[8]{};
        MAIN_THREAD_EM_ASM(
            {
                var d = Module["shadps4Gpu"].device;
                var w = Number($0) / 4;
                HEAPU32[w + 0] = d.features.has("texture-compression-bc") ? 1 : 0;
                HEAPU32[w + 1] = d.features.has("float32-filterable") ? 1 : 0;
                HEAPU32[w + 2] = d.features.has("depth-clip-control") ? 1 : 0;
                HEAPU32[w + 3] = d.features.has("depth32float-stencil8") ? 1 : 0;
                HEAPU32[w + 4] = d.features.has("dual-source-blending") ? 1 : 0;
                HEAPU32[w + 5] = d.limits.maxTextureDimension2D;
                HEAPU32[w + 6] = Math.min(d.limits.maxStorageBufferBindingSize, 4294967295);
                HEAPU32[w + 7] = d.features.has("rg11b10ufloat-renderable") ? 1 : 0;
            },
            words);
        f.bc = words[0] != 0;
        f.float32_filterable = words[1] != 0;
        f.depth_clip_control = words[2] != 0;
        f.depth32_stencil8 = words[3] != 0;
        f.dual_source = words[4] != 0;
        f.max_texture_size = words[5];
        f.max_binding_size = words[6];
        f.rg11b10_renderable = words[7] != 0;
        LOG_INFO(Render, "WebGPU features: bc={} float32-filterable={} depth-clip-control={} "
                         "depth32float-stencil8={} dual-source={} max texture {} max binding {}",
                 f.bc, f.float32_filterable, f.depth_clip_control, f.depth32_stencil8,
                 f.dual_source, f.max_texture_size, f.max_binding_size);
        return f;
    }();
    return features;
}

static void WhenFull() {
    thread_local double last = -1e9;
    thread_local u32 tries = 0;
    const double start = emscripten_get_now();
    tries = start - last < 100 ? tries + 1 : 1;
    if (tries == 4 || emscripten_is_main_browser_thread()) {
        emscripten_errf("no memory, also after waiting for it");
        std::abort();
    }
    do {
        emscripten_futex_wait(&in_flight, in_flight, 50.0);
        void* volatile some = std::malloc(tries == 1 ? 4_MB : 32_MB);
        std::free(some);
        last = emscripten_get_now();
        if (some != nullptr) {
            break;
        }
    } while (last - start < (tries == 1 ? 2000 : 8000));
    emscripten_errf("waited %.0f ms for memory", last - start);
}
[[maybe_unused]] static const auto before = std::set_new_handler(WhenFull);

Batch::Batch() = default;
Batch::~Batch() {
    FreeSides(sides);
    std::free(block);
}

void* Batch::Memory(void* old, u64 wanted, u64 needed, u64* got) {
    const double start = emscripten_get_now();
    while (true) {
        const u32 now = in_flight;
        if (void* memory = std::realloc(old, wanted)) {
            *got = wanted;
            return memory;
        }
        if (std::exchange(wanted, needed) == needed) {
            ASSERT_MSG(now != 0 || emscripten_get_now() - start < 20000, "no memory for {} MB of graphics work", needed >> 20);
            emscripten_futex_wait(&in_flight, now, now != 0 ? 1000.0 : 50.0);
        }
    }
}

void Batch::Reserve(u64 bytes) {
    if (bytes > room) {
        const u64 wanted = std::max({bytes, std::min(std::max(room * 2, usual), u64{12} << 20), u64{256} << 10});
        block = static_cast<u8*>(Memory(block, wanted, bytes, &room));
    }
}

u64 Batch::Aside(u64 size, u8** out) {
    size = Common::AlignUp(size, 16);
    if (sides == nullptr || sides->used + size > sides->size) {
        const u64 needed = Common::AlignUp(sizeof(Side), 16) + size;
        u64 got;
        auto* side = static_cast<Side*>(Memory(nullptr, std::max(needed, u64{512} << 10), needed, &got));
        *side = {sides, got, Common::AlignUp(sizeof(Side), 16)};
        sides = side;
        aside += got;
    }
    *out = reinterpret_cast<u8*>(sides) + std::exchange(sides->used, sides->used + size);
    return reinterpret_cast<u64>(*out);
}

u64 Batch::Take(u64 size) {
    const u64 offset = Common::AlignUp(used, UploadAlignment), end = offset + Common::AlignUp(std::max<u64>(size, 4), 4);
    Reserve(HeaderSize + end);
    std::memset(block + HeaderSize + used, 0, offset - used);
    std::memset(block + HeaderSize + offset + size, 0, end - offset - size);
    used = end;
    return offset;
}

u64 Batch::Allocate(u64 size, u8** out) {
    const u64 offset = Take(size);
    *out = block + HeaderSize + offset;
    std::memset(*out, 0, size);
    return offset;
}

u64 Batch::Upload(const void* data, u64 size) {
    const u64 offset = Take(size);
    std::memcpy(block + HeaderSize + offset, data, size);
    return offset;
}

u64 Batch::NextNumber() {
    static u64 last = 0;
    return ++last;
}

bool Batch::Submit(bool wait, Why why) {
    const u64 this_one = std::exchange(number, NextNumber());
    if (count == 0) {
        used = 0;
        return true;
    }
    text += ']';
    const u64 json_offset = HeaderSize + used;
    Reserve(json_offset + text.size());
    std::memcpy(block + json_offset, text.data(), text.size());
    const u64 kb = (room + aside) / 1024 + 1;
    for (u32 now; (now = in_flight) != 0 && now + kb > MaxInFlight;) {
        emscripten_futex_wait(&in_flight, now, 1000.0);
    }
    in_flight += static_cast<u32>(kb);
    alignas(8) std::atomic<u32> done{0};
    JsBatch header{
        .json = reinterpret_cast<u64>(block + json_offset),
        .json_size = text.size(),
        .upload = reinterpret_cast<u64>(block + HeaderSize),
        .upload_size = used,
        .done = wait ? reinterpret_cast<u64>(&done) : 0,
        .number = this_one,
    };
    static_assert(sizeof(JsBatch) + sizeof(Behind) <= HeaderSize);
    std::memcpy(block, &header, sizeof(header));
    new (block + sizeof(header)) Behind{kb, std::exchange(sides, nullptr)};
    aside = 0;
    usual = json_offset + text.size();
    text.clear();
    count = room = used = 0;
    MAIN_THREAD_ASYNC_EM_ASM({ Module["shadps4GpuSubmit"](Number($0)); }, std::exchange(block, nullptr));
    return !wait || WaitForBatch(done, why) == 1;
}

} // namespace Web::Gpu
