#include <array>
#include <cstdio>
#include <emscripten.h>
#include <emscripten/emmalloc.h>
#include <mimalloc.h>
#include "common/types.h"
#include "core/wasm_layout.h"

extern "C" void* _sbrk64(std::int64_t increment);
extern "C" u64 cinnabar_heap_extra_end();

extern "C" EMSCRIPTEN_KEEPALIVE double* cinnabar_heap() {
    using namespace Core::WasmLayout;
    static std::array<double, 4> now;
    const double extra = double(cinnabar_heap_extra_end() - HostExtraMin);
    now = {double(HostEnd - HostBase + HostExtraMax - HostExtraMin), double(reinterpret_cast<u64>(_sbrk64(0)) - HostBase) + extra, double(emmalloc_free_dynamic_memory()), extra};
    return now.data();
}

extern "C" EMSCRIPTEN_KEEPALIVE void cinnabar_heap_pieces() {
    struct Kind {
        u64 size, pieces, held;
    };
    struct Kinds {
        std::array<Kind, 256> all;
        u32 count;
    };
    static Kinds kinds;
    kinds = {};
    mi_heap_visit_blocks(
        mi_heap_main(), false,
        [](const mi_heap_t*, const mi_heap_area_t* area, void*, size_t, void* arg) {
            Kinds& to = *static_cast<Kinds*>(arg);
            u32 i = 0;
            while (i < to.count && to.all[i].size != area->block_size) {
                i++;
            }
            if (i == to.all.size()) {
                i--;
            } else if (i == to.count) {
                to.all[to.count++].size = area->block_size;
            }
            to.all[i].pieces += area->used;
            to.all[i].held += area->reserved;
            return true;
        },
        &kinds);
    u64 used = 0, held = 0;
    for (u32 i = 0; i < kinds.count; i++) {
        const Kind& k = kinds.all[i];
        used += k.size * k.pieces;
        held += k.held;
        std::printf("heap piece %llu used %llu held %llu\n", k.size, k.pieces, k.held);
    }
    const double* now = cinnabar_heap();
    std::printf("heap total used %.1f held %.1f taken %.1f between %.1f MB\n", used / 1048576.0, held / 1048576.0, now[1] / 1048576.0, now[2] / 1048576.0);
    std::fflush(stdout);
}
