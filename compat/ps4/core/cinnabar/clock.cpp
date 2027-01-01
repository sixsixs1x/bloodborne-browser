#include <cmath>
#include <emscripten.h>
#include "common/types.h"

extern "C" double emscripten_date_now();
extern "C" double cinnabar_now();
extern "C" double cinnabar_origin();
extern "C" u16 __wasi_clock_time_get(u32 clock, u64 /*precision*/, u64* to) {
    if (clock == 0) {
        *to = static_cast<u64>(std::llround(emscripten_date_now() * 1e6));
        return 0;
    }
    thread_local const double origin = cinnabar_origin();
    *to = static_cast<u64>(std::llround((origin + cinnabar_now()) * 1e6));
    return 0;
}
