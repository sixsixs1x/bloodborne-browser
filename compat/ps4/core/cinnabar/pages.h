#pragma once
#include <algorithm>
#include <atomic>
#include <vector>
#include <wasm_simd128.h>
#include "common/types.h"

namespace Core::Pages {

constexpr u64 kBits = 12, kSize = 1ULL << kBits, kCount = 1ULL << 20 << 1;
constexpr u64 kLongestWrite = 64;

inline bool Tracks(u64 address, u64 size) {
    return address >= 0x400000 && address + size <= kCount << kBits;
}

inline void Mark(u64 address, u64 size) {
    if (size == 0 || !Tracks(address, size)) {
        return;
    }
    for (u64 p = address >> kBits; p <= (address + size - 1) >> kBits; p++) {
        *reinterpret_cast<volatile u8*>(p) = 1;
    }
}

inline u64 epoch = 1;
inline void Wrote(u64 address, u64 size) {
    Mark(address, size);
    epoch++;
}
inline u32 now = 1;
inline std::vector<u32> changed(kCount);
inline std::vector<u32> block(kCount / 256 + 1);

inline u32 Changed(u64 page) {
    const auto take = [](u64 p) {
        if (*reinterpret_cast<volatile u8*>(p) != 0) {
            reinterpret_cast<std::atomic<u8>*>(p)->exchange(0);
            changed[p] = block[p >> 8] = ++now;
        }
        return changed[p];
    };
    return std::max(take(page - 1), take(page));
}

inline u32 Changed(u64 address, u64 size) {
    u32 latest = 0;
    for (u64 p = address >> kBits; p <= (address + size - 1) >> kBits; p++) {
        latest = std::max(latest, Changed(p));
    }
    return latest;
}

inline bool Same(u64 address, u64 size, u32 since) {
    u64 p = (address >> kBits) - 1;
    const u64 end = ((address + size - 1) >> kBits) + 1;
    bool same = true;
    for (u64 b = p >> 8; b <= (end - 1) >> 8; b++) {
        same &= block[b] <= since;
    }
    for (; same && p < end && p % 8 != 0; p++) {
        same = *reinterpret_cast<volatile u8*>(p) == 0;
    }
    for (; same && p + 8 <= end; p += 8) {
        same = *reinterpret_cast<volatile u64*>(p) == 0;
    }
    for (; same && p < end; p++) {
        same = *reinterpret_cast<volatile u8*>(p) == 0;
    }
    return same || Changed(address, size) <= since;
}

inline bool Unmarked(u64 first) {
    u64 any = *reinterpret_cast<volatile u8*>(first - 1);
    for (u64 p = first; p < first + 256; p += 8) {
        any |= *reinterpret_cast<volatile u64*>(p);
    }
    return any == 0;
}

inline bool EightSame(u64 first, const u32* since) {
    if ((*reinterpret_cast<volatile u8*>(first - 1) | *reinterpret_cast<volatile u64*>(first)) != 0) {
        return false;
    }
    v128_t old = wasm_i32x4_const_splat(0);
    for (u32 i = 0; i < 8; i += 4) {
        const v128_t latest = wasm_u32x4_max(wasm_v128_load(&changed[first + i - 1]), wasm_v128_load(&changed[first + i]));
        const v128_t then = wasm_v128_load(since + i);
        old = wasm_v128_or(old, wasm_v128_or(wasm_u32x4_gt(latest, then), wasm_i32x4_eq(then, wasm_i32x4_const_splat(0))));
    }
    return !wasm_v128_any_true(old);
}

inline bool OnlyBefore(u64 address, u64 size, u32 since) {
    const auto page = changed.begin();
    return std::all_of(page + (address >> kBits), page + ((address + size - 1) >> kBits) + 1, [&](u32 c) { return c <= since; });
}
}
